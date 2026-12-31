#pragma once
#include "jage/animation/posture.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// What a blast, a blow or a hard landing does to a figure (manual chapter 32, "Reactions"): the parts of a movement modifier that have a
// direction and an end of their own.
namespace jage::animation {

// Trunk and head bend the way of the force and come back; the legs go on.
struct FlinchPart {
    float seconds = 0.35f;
    StrengthValue trunk{.low = 0, .high = 0, .keys = {}}, head{.low = 0, .high = 0, .keys = {}};
    StrengthValue sink{.low = 0, .high = 0, .keys = {}};  // of the leg's length
};
// The figure is moved out of its way and catches itself.
struct StaggerPart {
    StrengthValue way{.low = 0, .high = 1, .keys = {}};   // metres
    StrengthValue seconds{.low = 0.6f, .high = 0.6f, .keys = {}};
    StrengthValue back{.low = 0.3f, .high = 0.3f, .keys = {}};
    float dodge_from = 1;                 // of its seconds
    StrengthValue lean{.low = 0, .high = 0, .keys = {}};
};
// It goes limp, lies and gets up, on a figure with a physical assembly.
struct FallPart {
    float after = 0.25f;                  // seconds
    float brace = 1;
    float down = 1;                       // seconds
};
// The modifier that stays behind when this one has run its time.
struct AfterPart {
    schema::AssetRef<MoveModifierAssetTag> modifier{};
    StrengthValue strength;
};

// A stagger `seconds` after it began, over the `dt` seconds before that.
struct StaggerNow {
    float speed = 0;                      // m/s it is moved with: those of all ticks together are its way
    float left = 0;                       // metres still to go
    float control = 1;                    // 0 to 1: the player's share
    bool dodge = true;                    // it may be broken off
};
[[nodiscard]] StaggerNow stagger_at(const StaggerPart& part, float strength, float seconds, float dt) noexcept;
// The way of a yaw in the world: 0 is +z, 90 is +x.
[[nodiscard]] Vec3 way_of(float degrees) noexcept;

// `way`: where the force goes, in the figure's model space, a unit on its ground.
void add_flinch(PostureDrawn& out, const FlinchPart& part, float strength, float weight, float seconds, Vec3 way, Vec3 front) noexcept;
void add_stagger(PostureDrawn& out, const StaggerPart& part, float strength, float weight, float seconds, Vec3 way, Vec3 front) noexcept;

}  // namespace jage::animation

JAGE_SCHEMA_TRAITS_NAMED(jage::animation::FlinchPart, "FlinchPart");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::StaggerPart, "StaggerPart");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::FallPart, "FallPart");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::AfterPart, "AfterPart");

JAGE_FP_STRICT_END
