#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/snapshot.hpp"
#include "jage/replication/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Lag compensation (manual 27 "Lag compensation"): the server rewinds the other ghosts to the tick a client saw.
namespace jage::replication {

class Interest;

// The shape of a ghost without a rig: a sphere around the Transform's position plus `center`.
struct NetHitShape {
    float radius = 0.5f;
    schema::Vec3 center{};
};

// The capsules a ghost is hit by: a rig of LagCompensation::add_rig, in the ghost's root space; 0 is none (its NetHitShape).
struct NetHitRig {
    std::uint32_t rig = 0;
};

// One capsule of a rig: the segment a to b in the root's space, its radius and the zone a game names (head, torso, limb).
struct HitCapsule {
    schema::Vec3 a{}, b{};
    float radius = 0;
    std::uint32_t zone = 0;
};

// A ghost as it stood at a rewound view: its root pose, and its rig or its sphere.
struct HitCandidate {
    ecs::Entity entity{};
    std::int32_t ghost = 0;
    schema::Vec3 position{};
    schema::Quat rotation{};
    float scale = 1;             // a rig's: the Transform's largest axis scale
    std::uint32_t rig = 0;
    float radius = 0;            // a sphere's, when rig is 0
    schema::Vec3 center{};
    schema::Vec3d world_position{};
    schema::Quatd world_rotation{};
};

struct RewindHit {
    ecs::Entity entity{};
    float distance = 0;
    schema::Vec3 point{};
    std::uint32_t zone = 0;
};

struct RewindHitWorld {
    ecs::Entity entity{};
    double distance = 0;
    schema::Vec3d point{};
    std::uint32_t zone = 0;
};

class LagCompensation {
public:
    // `ticks` of history: the anti-abuse bound of a rewind (lag_ticks; the large-world game 64).
    explicit LagCompensation(std::uint32_t ticks = 30);
    // A rig of capsules in a root's space; its id (from 1) goes into NetHitRig. Registration allocates, a query never does.
    std::uint32_t add_rig(std::span<const HitCapsule> capsules);
    [[nodiscard]] std::span<const HitCapsule> rig(std::uint32_t id) const noexcept JAGE_LIFETIMEBOUND;

    // The server after each tick: open the tick, add every enabled ghost with a Transform or WorldPosition by its slot, close it.
    void begin(NetTick tick, std::uint32_t slots);
    void add(std::uint32_t slot, ecs::Entity e, std::int32_t ghost, const schema::Vec3& position, const schema::Quat& rotation, float scale, std::uint32_t rig,
             const NetHitShape& shape, bool indexed);
    void add_world(std::uint32_t slot, ecs::Entity e, std::int32_t ghost, const schema::Vec3d& position, const schema::Quatd& rotation, float scale, std::uint32_t rig,
                   const NetHitShape& shape, bool indexed);
    void end();
    // Drops every recorded tick: the simulation went back to an earlier step and the old ticks name another timeline.
    void forget() noexcept;
    void set_world_space(scene::WorldSpace space) noexcept { world_space_ = space; }
    [[nodiscard]] scene::WorldSpace world_space() const noexcept { return world_space_; }
    // The world whose floating origin the history follows: before the next record or query a move maps every recorded root into the new frame.
    void watch_origin(ecs::World& w);
    // The spatial index of the ghosts whose `indexed` is set, rebuilt at `tick`: the reach cull of every query.
    void use_index(const Interest* index, NetTick tick) noexcept;
    // The largest distance of a recorded root from where the index holds it (the index places a ghost by its quantised image).
    void set_index_gap(float metres) noexcept { index_gap_ = metres; }

    // The tick a shooter saw: `now` minus the interpolation delay its client reported, clamped to the history.
    [[nodiscard]] NetTick view_tick(const ecs::World& w, ecs::Entity shooter, NetTick now) const;
    // Into the history, one tick short of its oldest so the tick before a view is held too (64 ticks clamp at 62 back).
    [[nodiscard]] NetTick clamp(NetTick tick) const noexcept;
    [[nodiscard]] NetTick oldest() const noexcept;
    [[nodiscard]] NetTick newest() const noexcept;

    // A view is a tick and the fraction from the tick before it (0) to it (1), as the client drew it.
    // The ghosts whose root stood within `reach` of `center` at the view, posed by the fraction; valid until the next query.
    [[nodiscard]] std::span<const HitCandidate> gather(NetTick tick, float fraction, const schema::Vec3& center, float reach, ecs::Entity ignore = {}) const;
    [[nodiscard]] std::span<const HitCandidate> gather_world(NetTick tick, float fraction, const schema::Vec3d& center, double reach, ecs::Entity ignore = {}) const;
    // The nearest capsule or sphere a ray hits at the view, ignoring `ignore`.
    [[nodiscard]] bool raycast(NetTick tick, float fraction, const schema::Vec3& origin, const schema::Vec3& direction, float max_distance, RewindHit& hit,
                               ecs::Entity ignore = {}) const;
    [[nodiscard]] bool raycast(NetTick tick, const schema::Vec3& origin, const schema::Vec3& direction, float max_distance, RewindHit& hit,
                               ecs::Entity ignore = {}) const {
        return raycast(tick, 1, origin, direction, max_distance, hit, ignore);
    }
    [[nodiscard]] bool raycast_world(NetTick tick, float fraction, const schema::Vec3d& origin, const schema::Vec3d& direction, double max_distance, RewindHitWorld& hit,
                                     ecs::Entity ignore = {}) const;
    [[nodiscard]] bool raycast_world(NetTick tick, const schema::Vec3d& origin, const schema::Vec3d& direction, double max_distance, RewindHitWorld& hit,
                                     ecs::Entity ignore = {}) const {
        return raycast_world(tick, 1, origin, direction, max_distance, hit, ignore);
    }
    // Every ghost a capsule from `a` to `b` of `radius` touches at the view, nearest to `a` first; a sphere when a equals b, by the gap
    // from `a` to the ghost's surface and a point on it. Equal distances go by entity id.
    void overlap(NetTick tick, float fraction, const schema::Vec3& a, const schema::Vec3& b, float radius, std::vector<RewindHit>& out, ecs::Entity ignore = {}) const;
    void overlap(NetTick tick, const schema::Vec3& center, float radius, std::vector<RewindHit>& out, ecs::Entity ignore = {}) const {
        overlap(tick, 1, center, center, radius, out, ignore);
    }
    void overlap_world(NetTick tick, float fraction, const schema::Vec3d& a, const schema::Vec3d& b, double radius, std::vector<RewindHitWorld>& out,
                       ecs::Entity ignore = {}) const;
    void overlap_world(NetTick tick, const schema::Vec3d& center, double radius, std::vector<RewindHitWorld>& out, ecs::Entity ignore = {}) const {
        overlap_world(tick, 1, center, center, radius, out, ignore);
    }
    // Where `e` stood at `tick`; false when the history holds no pose of it there.
    [[nodiscard]] bool position(NetTick tick, ecs::Entity e, schema::Vec3& out) const;
    [[nodiscard]] bool position_world(NetTick tick, ecs::Entity e, schema::Vec3d& out) const;
    // A capsule of a candidate in world space.
    [[nodiscard]] static HitCapsule posed(const HitCandidate& c, const HitCapsule& local) noexcept;
    [[nodiscard]] std::uint64_t queries() const noexcept { return queries_; }
    // The recorded ghosts the last query tested: what the reach cull left of the history's ghosts.
    [[nodiscard]] std::size_t considered() const noexcept { return considered_; }
    [[nodiscard]] std::size_t bytes() const noexcept;  // the history and the rigs

    // Writes the view's poses into the live Transforms (within `reach` of `center`, every recorded ghost below 0) and puts the
    // present back on destruction, so any query (a physics engine's sweep) runs against the rewound world. One scope at a time.
    class Scope {
    public:
        Scope(LagCompensation& lag, ecs::World& w, NetTick tick, float fraction = 1, const schema::Vec3& center = {}, float reach = -1);
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    private:
        LagCompensation& lag_;
        ecs::World& world_;
    };

private:
    struct Body {
        schema::Vec3d position{};
        schema::Quatd rotation{};
        schema::Vec3 center{};
        float radius = 0;  // the sphere's; a rig's scale
        std::uint32_t rig = 0;
        std::int32_t ghost = 0;  // 0: no ghost in this slot at the tick
        ecs::Entity entity{};
    };
    struct Frame {
        std::uint32_t tick = 0;
        std::uint32_t slots = 0;
        double drift = 0;                   // the sum of every tick's largest step up to this one
        float bound = 0;                    // the largest reach of a shape from its root
        std::vector<Body> bodies;           // by ghost slot
        std::vector<std::uint8_t> kept;     // by slot, 1: a world place or a parent's, which no origin move changes, whether the ghost still lives or not
        std::vector<std::uint32_t> unindexed;  // recorded slots the index does not hold
        std::vector<std::uint32_t> changed;    // slots whose ghost came, went or was replaced since the tick before
    };
    struct Last {
        std::int32_t ghost = 0;
        bool kept = false;
        schema::Vec3d position{};
    };
    void record(std::uint32_t slot, ecs::Entity e, std::int32_t ghost, const schema::Vec3d& position, const schema::Quatd& rotation, float scale, std::uint32_t rig,
                const NetHitShape& shape, bool indexed, bool kept);
    [[nodiscard]] const Frame* frame(std::uint32_t tick) const noexcept;
    void follow_origin() const;
    [[nodiscard]] bool candidate(const Frame& at, const Frame* before, std::uint32_t slot, float fraction, HitCandidate& out) const noexcept;
    void collect(NetTick tick, float fraction, const schema::Vec3d& center, double reach, ecs::Entity ignore) const;

    // mutable: a query follows a floating origin's move before it reads the history
    mutable std::vector<Frame> frames_;
    std::uint32_t newest_ = 0, count_ = 0;
    Frame* open_ = nullptr;
    double base_ = 0;
    scene::WorldSpace world_space_ = scene::WorldSpace::Local;
    mutable std::vector<Last> last_;  // per slot the root last recorded, across ticks the ghost was not
    std::vector<HitCapsule> capsules_;
    std::vector<std::uint32_t> rig_start_;   // per rig id its first capsule; rig_start_[id + 1] ends it
    std::vector<float> rig_bound_;
    const Interest* index_ = nullptr;
    mutable bool index_stale_ = false;  // the origin moved after the index was given
    mutable std::unique_ptr<scene::OriginWatch> origin_;
    const ecs::World* world_ = nullptr;
    float index_gap_ = 0;
    NetTick index_tick_{};
    mutable std::vector<std::uint32_t> slots_;
    mutable std::vector<HitCandidate> candidates_;
    mutable std::vector<RewindHitWorld> overlap_scratch_;
    mutable std::vector<std::uint32_t> stamp_;
    mutable std::uint32_t generation_ = 0;
    struct Saved {
        ecs::Entity entity{};
        schema::Vec3 position{};
        schema::Quat rotation{};
        bool has_world = false;
        schema::Vec3d world_position{};
        schema::Quatd world_rotation{};
    };
    std::vector<Saved> saved_;
    std::vector<ecs::Entity> posed_;
    physics::BodyHold held_;
    mutable std::uint64_t queries_ = 0;
    mutable std::size_t considered_ = 0;
};

}  // namespace jage::replication

JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetHitShape, "NetHitShape");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetHitRig, "NetHitRig");

JAGE_FP_STRICT_END
