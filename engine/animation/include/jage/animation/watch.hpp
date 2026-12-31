#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

#include "jage/animation/animator.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/motion_matching.hpp"
#include "jage/animation/movement.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/origin.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Who looks on while figures move (manual chapter 32, "Rewind"): `jage` and its editor link a watcher, a player links none.
namespace jage::animation {

// What a tick's pose search set out from; `made` is false on a tick that played on without one.
struct SearchSeen {
    bool made = false, run_out = false;
    std::int32_t clip = -1, frame = -1;
    std::uint32_t tags = 0, playing_tags = 0;        // it chose by: a modifier's own where they gave the take
};
// One animator after its tick.
struct TickSeen {
    ecs::Entity entity;
    std::uint64_t step = 0;                          // the simulation's
    float seconds = 0;                               // a tick's length
    const std::shared_ptr<Definition>& definition;
    const AnimatorState& state;
    const MotionMatcher* matcher = nullptr;          // null while the graph plays the base layer
    const MotionMatchState* matched = nullptr;
    const std::shared_ptr<PoseDatabase>& database;
    SearchSeen search;
    const AnimationEvents* events = nullptr;
    const MoveModifiers* moves = nullptr;            // as this tick's search found them
};

enum class SolverKind : std::uint8_t { FootLock, IkGoal, LookAt, FullBody, IkChain, WarpTarget };
struct SolverTarget {
    SolverKind kind = SolverKind::FootLock;
    std::int16_t bone = -1;                          // the one it draws, -1 for the root
    float weight = 0;
    Vec3 position{};                                 // in the world
};
// One animator as a frame draws it.
struct PoseSeen {
    ecs::Entity entity;
    std::uint64_t step = 0;                          // the last one done
    float alpha = 0;                                 // the share of the tick shown
    const Mat4& root;
    const Skeleton& skeleton;
    const Pose& model;
    std::array<int, 2> feet{-1, -1};
    std::array<float, 2> contacts{};
    std::array<float, 2> ground{};                   // under each foot, over the figure's origin; 0 where nothing probes for it
    std::span<const SolverTarget> targets;
};
struct PastFrame {
    Mat4 root;
    std::span<const Bone> model;
};

// Reads the simulation and never writes to it. Every call comes from the thread that steps or presents the world.
class Watcher {
public:
    using NameOfEntity = std::function<std::string(ecs::Entity)>;
    virtual ~Watcher() = default;
    // Before a world's animators are handed over; false when nobody looks at this world. A replayed tick hands over the predicted ones alone.
    virtual bool ticks(const ecs::World& world, std::span<const ecs::Entity> animators, const NameOfEntity& name, bool replay) = 0;
    [[nodiscard]] virtual bool watches(std::uint64_t world, ecs::Entity entity) const = 0;
    virtual void ticked(std::uint64_t world, const TickSeen& seen) = 0;
    virtual void drawn(std::uint64_t world, const PoseSeen& seen) = 0;
    // A past frame in place of the one just made, null for the one just made.
    [[nodiscard]] virtual const PastFrame* past(std::uint64_t world, ecs::Entity entity) const = 0;
    virtual void origin_moved(std::uint64_t world, const scene::OriginWatch& origin) = 0;
    virtual void forget(std::uint64_t world) = 0;
};
// Null takes the watcher away; without one a tick and a frame test one pointer each.
void set_watcher(Watcher* watcher) noexcept;

}  // namespace jage::animation

JAGE_FP_STRICT_END
