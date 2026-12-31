#pragma once
#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "movement_run.hpp"
#include "jage/animation/gait.hpp"
#include "jage/animation/posture.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The uneven gait of one figure: its clock in the tick and what a frame draws, without a world or a library.
namespace jage::animation::detail {

struct FigureGait {
    std::vector<schema::StringId> asked;                      // the names it was bound for
    std::vector<std::pair<schema::StringId, int>> names;      // left, right and the feet by their bones: the place in `feet`
    std::vector<int> feet, source_feet;                       // on its skeleton, and on the database's when takes are retargeted
    std::vector<GaitLeg> legs;
    std::vector<std::vector<int>> chains;
    int hips = -1;
    struct Falls { std::weak_ptr<const void> owner; std::shared_ptr<const ClipSteps> steps; };
    std::unordered_map<const Clip*, Falls> steps;             // `owner`: what holds the clip
    // The drawn frame; lengths of `lead` and `set` are metres in the world, level.
    struct Drawn {
        GaitDrawn shown, off;
        float fade = 0;
        Vec3 lead{};                                          // how far the body stands before the character
        std::array<Vec3, kMostLegs> set{};                    // how far each foot is set beside its clip's place: fixed as it comes down
        std::array<float, kMostLegs> aloft{};                 // how far through its way in the air it is, 0 on the ground
        Vec3 went{};                                          // metres a second its steps carry it over the ground
        Vec3 way{0, 0, 1};
        float beside = 0;                                     // MoveModifiers.beside at that frame
        std::uint32_t clock = 0, jump = 0;
        const Clip* source = nullptr;
        bool acts = false;
        Vec3 travel{};                                        // a second, how far its clips go by their standing feet; model units, in the character's frame
        Vec3 ahead{};                                         // `lead` and `set` in model units, in the character's frame
        std::array<Vec3, kMostLegs> beside_clip{};
        float share = 1;                                      // what other clips on the legs left to it
    } drawn;
    // The last ticks by their clock, for a frame that comes after several: how far each took the steps beside the character.
    struct Passed {
        std::uint32_t clock = ~0u;
        float known = 0;                                      // how much of the steps goes as fast as the character
        Vec3 clips{};                                         // metres a second the others go
        float beside = 0;                                     // seconds, and metres in the world
        Vec3 way{};
        bool whole = false;
    };
    std::array<Passed, 8> passed{};
    std::uint64_t frame = ~0ull;
    bool live = false;
    // Something is left of a gait that is over.
    [[nodiscard]] bool settles() const {
        return drawn.fade > 0 || dot(drawn.lead, drawn.lead) > 0 || std::ranges::any_of(drawn.set, [](Vec3 s) { return dot(s, s) > 0; });
    }
    [[nodiscard]] GaitRig rig(int head, std::span<const int> spine, std::span<const JointLimit> limits) const { return {hips, head, legs, spine, chains, limits}; }
};
// How one figure holds itself: its body, the numbers of a frame and the swing of its hanging arms.
struct FigurePosture {
    std::optional<BodyRig> rig;
    PostureDrawn drawn;
    std::array<ArmSwing, 2> swings;
    float stands = 1;                     // how much of its stance and its sway shows: none in an action
    std::uint64_t frame = ~0ull;
    bool live = false;
};
struct BaseClip { const Clip* clip = nullptr; float weight = 0, time = 0, rate = 1; bool driven = false; };  // `driven`: a distance or a parameter sets its time
// What moves a figure over the ground.
enum class Moved : std::uint8_t {
    Known,                                // a controller, and its velocity is known
    AsClip,                               // game code: taken as fast as its clips go
    ByClip,                               // its clips themselves, also where the game applies their root motion
    Acts,                                 // an action with a take of its own
};
// How a figure goes in a tick: `velocity` of its capsule in the last one, `leg`: metres of its longest.
struct GaitTick {
    float dt = 0;
    Moved moved = Moved::AsClip;
    Vec3 velocity{};
    float speed = 0, leg = 0, share = 1;
    Quat facing{};
};
struct GaitFrame {
    float seconds = 0;                    // of the simulation since the frame before
    Moved moved = Moved::AsClip;
    Vec3 velocity{};                      // the capsule's in the world
    Bone to_world;
    std::uint32_t jump = 0;               // another number: another take
    bool fresh = false;                   // nothing to go on from
    float alpha = 1;                      // of the way through the last tick
    float share = 1;                      // what other clips on the legs leave to the gait
};

// The values of every leg from the parts at work, by the share left to them; false while they leave it even.
bool legs_at_work(const FigureGait& g, std::span<const WorkingPart> parts, std::array<LegGait, kMostLegs>& legs, float share = 1);
// How fast the clips of its base layer go in the next tick.
void step_clock(MoveModifiers& m, FigureGait& g, std::span<const WorkingPart> parts, std::span<const BaseClip> base, const GaitTick& t);
void gait_frame(FigureGait& g, const MoveModifiers& m, std::span<const WorkingPart> parts, std::span<const BaseClip> base, const GaitFrame& f);

}  // namespace jage::animation::detail

JAGE_FP_STRICT_END
