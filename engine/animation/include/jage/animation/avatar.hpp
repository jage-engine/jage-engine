#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/clip.hpp"
#include "jage/animation/skeleton.hpp"
#include "jage/core/json.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Avatars and retargeting (manual chapter 32, "Avatars"): a rig's bones mapped onto a skeleton profile, the mapping decided by topology and joint names; clips move between rigs by rotations relative to each rig's rest pose.
namespace jage::animation {

enum class Side : std::uint8_t { Centre = 0, Left = 1, Right = 2 };
// One slot of a profile: where it hangs and how it lies in the profile's rest pose (x right, y up, z forward).
struct ProfileSlot {
    std::string name;
    std::string parent;          // empty for the profile's root
    std::string kind;            // hips, spine, chest, neck, head, shoulder, upper_arm, lower_arm, hand, upper_leg, lower_leg, foot, toes, finger, socket, control, tail, root
    Side side = Side::Centre;
    Vec3 direction{0, 1, 0};     // towards the slot's child in the rest pose
    bool required = false;
    std::vector<std::string> hints;  // name fragments that confirm the slot ("thigh", "upperleg")
};
struct Profile {
    std::string name;
    std::vector<ProfileSlot> slots;
    [[nodiscard]] int slot(std::string_view name) const noexcept;
};
// The built-in profiles: "humanoid" (Unity's HumanBodyBones), "humanoid-24", "quadruped". Profiles are data: a
// `.profile.json` document (format "jage-skeleton-profile") reads into the same form.
[[nodiscard]] const Profile* builtin_profile(std::string_view name) noexcept;
[[nodiscard]] std::span<const Profile> builtin_profiles() noexcept;
[[nodiscard]] bool profile_from_json(const core::json::Value& v, Profile& out, std::string& error);
[[nodiscard]] core::json::Value profile_to_json(const Profile& p);

// The parts of a body a layer of a graph is kept to (Layer::body): hips, spine, head, left_arm, right_arm, left_fingers, right_fingers,
// left_leg, right_leg. The front legs of an animal are its arms. A slot outside the body has none.
[[nodiscard]] std::span<const std::string_view> body_parts() noexcept;
[[nodiscard]] std::string_view body_part(const ProfileSlot& slot) noexcept;

struct SlotBinding { std::string slot, bone; bool locked = false; };
// A twist bone on a limb slot's bone, retargeted to `child` of the next slot's roll less `undo` of the slot bone's own roll.
struct TwistBinding { std::string bone, slot; float child = 0, undo = 0; bool locked = false; };
// How far the skin lies out from the bones where a hand is held to the body, in metres, for the left and the right hand; `place` a BodyPlace, or Palm for the
// hand's own thickness (manual 32, "Posture and balance"). A place of the trunk has a row for each `bone` its skin bends with, the one in the middle first.
struct SkinPlace { std::string place; float left = 0, right = 0; std::string bone{}; };
// An avatar document (`.avatar.json`, format "jage-avatar"): the rig, its profile and the slot mapping.
struct Avatar {
    std::string name, profile;
    Skeleton skeleton;
    std::vector<SlotBinding> map;
    std::vector<TwistBinding> twists;
    std::vector<SkinPlace> skin;  // measured on the model's own mesh, empty without one
    float height = 0;            // hips above the lowest foot in the rest pose, the retargeting scale
    std::vector<std::string> issues;
    [[nodiscard]] int bone_of(std::string_view slot) const noexcept;
};
[[nodiscard]] bool avatar_from_json(const core::json::Value& v, Avatar& out, std::string& error);
[[nodiscard]] core::json::Value avatar_to_json(const Avatar& a);
// Per bone of `skeleton` 1 in the named parts and 0 outside; a bone without a slot goes with the nearest one above it that has one.
[[nodiscard]] std::vector<float> body_weights(const Skeleton& skeleton, const Avatar& avatar, std::span<const std::string> parts);

// Left and right swapped across the model's x = 0 plane: per rig bone the bone whose pose it takes, -1 to keep its own.
struct Mirror {
    std::vector<int> partner;
    std::vector<Quat> correction;  // per bone: from the partner's reflected rest to its own, in model space
    [[nodiscard]] bool empty() const noexcept { return partner.empty(); }
};
// Empty when the avatar pairs no left slot with its right slot on bones of `rig`.
[[nodiscard]] Mirror make_mirror(const Avatar& avatar, const Skeleton& rig);
void mirror_pose(const Mirror& mirror, const Skeleton& rig, const Pose& pose, Pose& out);

// The mapper's proposal for a rig on a profile; locked slots and twist entries of `keep` stay. Issues name what stayed unmapped.
[[nodiscard]] Avatar auto_map(const Skeleton& rig, const Profile& profile, const Avatar* keep = nullptr);

// The rig check an artist sees on import and before a Bridge send (manual 32, "Rig check"): the mapper's proposal held
// against the bone names; `line` is "Rig: humanoid ok (N slots)" or the skeleton standard expected and every problem.
struct RigCheck {
    bool ok = false;
    bool hips = false;           // the mapper found hips with two legs and a spine: the rig is meant as a body
    std::size_t slots = 0;
    std::vector<std::string> problems;
    std::string line;
};
[[nodiscard]] RigCheck check_rig(const Skeleton& rig, const Profile& profile, const Avatar* keep = nullptr);
// Keys every model import: raised with each change of the mapper, the profiles or the check, so cached rig lines go.
inline constexpr std::uint32_t kRigCheckVersion = 5;
// The rig of the model's first skin, the one `jage anim avatar` maps; a model without a skin fails.
[[nodiscard]] RigCheck check_model_rig(const assets::Model& model, const Profile& profile);

// Rotations of the source's slots relative to its rest, on the target's rest; the hips' travel scaled by the height ratio.
struct Retarget {
    std::vector<std::pair<int, int>> pairs;  // (source bone, target bone), parent first in the target
    std::vector<Quat> source_rest, target_rest;  // model-space rest rotations per pair
    int source_hips = -1, target_hips = -1;
    Vec3 source_hips_rest{}, target_hips_rest{};  // the target's at the height that puts its feet where the source's stand
    float scale = 1;
    Quat align{};                              // turns the source's facing onto the target's (rigs stored facing +z, -z or turned)
    std::vector<std::string> issues;           // target slots the source does not have: they follow their parent
    struct Twist {
        int bone = -1, slot_bone = -1, child_bone = -1;
        float child = 0, undo = 0;
        Quat rest_turn{};  // the slot bone's rest turned to the twist bone's
        int source = -1, source_slot = -1;  // only on a clip with a matching rotation track
        Vec3 source_axis{};
        Quat source_rest{};
    };
    std::vector<Twist> twists;                 // the target's twist bones, set after the slots, a bone below another twist bone after it
};
[[nodiscard]] Retarget make_retarget(const Avatar& source, const Avatar& target);
// The direction a mapped rig faces in its model space (on the ground plane), from its thighs: left = up x forward.
[[nodiscard]] Vec3 facing(const Avatar& avatar);
// `source` is a local pose of the source rig; `target` (sized to the target rig) receives the retargeted local pose.
void retarget(const Retarget& r, const Skeleton& source_rig, const Skeleton& target_rig, const Pose& source, Pose& target);
// A clip of the source rig as a clip of the target rig (the bake the runtime prefers when the pipeline produced it).
[[nodiscard]] ClipSource bake_retargeted(const Clip& clip, const Avatar& source, const Avatar& target);

}  // namespace jage::animation

JAGE_FP_STRICT_END
