#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/animation/clip.hpp"
#include "jage/animation/graph.hpp"
#include "jage/animation/skeleton.hpp"
#include "jage/core/json.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Hand animation libraries in Handcraft's layout, retargeted onto avatar finger slots (manual 32, "Hand animation library").
namespace jage::animation {

// The finger bones in the library's order: index, middle, ring, little, thumb, each proximal to distal.
inline constexpr std::size_t kHandBones = 15;
inline constexpr std::array<std::string_view, 5> kHandDigits = {"index", "middle", "ring", "pinky", "thumb"};
// The humanoid slots of those bones on one side ("LeftIndexProximal", ...).
[[nodiscard]] std::array<std::string, kHandBones> hand_slots(Side side);

struct HandEvent { std::uint32_t frame = 0; std::string label; std::uint8_t digits = 0; };  // digits: bit 0 index .. bit 4 thumb
struct HandContact { std::uint8_t digit = 0; std::uint32_t first = 0, last = 0; };  // frames, inclusive
struct HandProp {
    std::string kind, style, attachment;  // attachment: "fixed" (the prop stays in the world) or "carry"
    Vec3 center{};                        // millimetres in the wrist frame of the left hand (the right mirrors z)
    std::vector<float> size;
    Vec3 rotation{};                      // degrees, three.js Euler order ZYX: the turn qz * qy * qx
    bool stays = true;
    std::vector<std::array<float, 6>> path;  // per frame: offset in millimetres and turn in degrees
};
struct HandTake {
    std::string id, label, group, description, entry, exit, partner;
    bool loop = false;
    std::uint32_t frames = 0;
    float duration = 0;
    std::array<std::string, 2> clips, wrist_clips;  // left, right: the bank's take names
    std::vector<HandEvent> events;
    std::vector<HandContact> contacts;
    std::optional<HandProp> prop;
};
struct HandLibrary {
    float rate = 60;
    std::string bank;  // the glTF file beside the catalog
    std::vector<std::string> groups;
    std::vector<HandTake> takes;
    std::array<std::vector<std::string>, 2> masks;  // left, right: the finger bones a take writes
    [[nodiscard]] const HandTake* find(std::string_view id) const noexcept;
};
// catalog.json (schema hand-motion/1), bindings.json (hand-bindings/1) and objects.json of one library.
[[nodiscard]] bool hand_library_from_json(const core::json::Value& catalog, const core::json::Value& bindings, const core::json::Value& objects, HandLibrary& out, std::string& error);
// The three documents and the bank of a library folder; the bank through the engine's glTF import.
[[nodiscard]] bool load_hand_library(std::string_view folder, HandLibrary& library, assets::Model& bank, std::string& error);
[[nodiscard]] core::json::Value hand_take_to_json(const HandTake& take, bool with_path);

// One hand of a rig in its rest pose: the hand bone, the finger bones and where they lie and point in the hand bone's frame.
struct HandRig {
    Side side = Side::Left;
    int hand = -1;
    std::array<int, kHandBones> bones{};
    std::array<Vec3, kHandBones> position{};   // each bone's start
    std::array<Vec3, kHandBones> direction{};  // along each bone: to the next one, else as the bone before it turned with the bone
    std::array<Quat, kHandBones> rest{};       // each bone's turn
    std::vector<std::string> missing;          // slots without a bone
};
// The fingers by the avatar's slots; without an avatar (or for a slot it leaves empty) by the UE5 Mannequin names.
[[nodiscard]] bool hand_rig(const Skeleton& rig, const Avatar* avatar, Side side, HandRig& out, std::string& error);

// Handcraft's retarget/adapter.js method: palms from the finger roots both hands have, per bone a frame along it.
struct HandRetarget {
    HandRig source, target;
    Quat align{};                              // the source palm's frame onto the target's
    std::array<Quat, kHandBones> fix{};        // per bone: the source bone's turn off its frame undone, the target's applied
    float scale = 1;                           // target palm length over the source's
};
[[nodiscard]] bool make_hand_retarget(const HandRig& source, const HandRig& target, HandRetarget& out, std::string& error);
// The target's finger bones (and with `wrist` its hand bone) from a source local pose; other bones keep `target`'s values.
void retarget_hand(const HandRetarget& r, const Skeleton& source_rig, const Skeleton& target_rig, const Pose& source, Pose& target, bool wrist);
// A prop's pose in the target hand bone's frame at a fractional frame of the take's object path.
[[nodiscard]] Bone hand_prop_pose(const HandRetarget& r, const HandProp& prop, float frame);

struct HandBake {
    bool wrist = false;
    std::string prop;   // the entity below the animator whose Attachment follows a carried prop's path ("" leaves it out)
};
// A take as a clip: finger rotations, catalog events, touch.<digit> and lift.<digit> markers, a carried prop's Attachment curves.
[[nodiscard]] bool bake_hand_take(const HandLibrary& library, const HandTake& take, Side side, const assets::Model& bank, const Skeleton& target_rig,
                                  const HandRetarget& r, const HandBake& options, ClipSource& out, std::string& error);
// The avatar mask of one side's finger slots (and the hand slot with `wrist`).
[[nodiscard]] AvatarMask hand_mask(Side side, bool wrist);
// The licence text an import writes beside a game's clips.
[[nodiscard]] std::string hand_library_notice(std::string_view license_text);
// Lists `entry` (a path relative to the project folder) once in project.json settings build.loose; true when it was added.
bool list_loose_file(core::json::Value& settings, std::string_view entry);

// What an import writes: a clip document per take and side, the two masks and the notice, paths relative to `out_folder`.
struct HandImport {
    std::string library, out_folder;
    const Avatar* avatar = nullptr;   // the target rig's avatar (humanoid finger slots)
    Skeleton target;
    std::vector<std::string> takes;   // empty: every take
    bool left = true, right = true, wrist = false;
    std::string prop;                 // the entity a carried prop's curves name ("" bakes none)
};
struct HandImportResult {
    std::vector<std::string> files;
    std::string notice, bank_rig, target_rig;
    std::array<std::string, 2> hands;   // the target's hand bones, the bones a prop's Attachment names
    std::vector<std::string> missing;   // the target's finger slots without a bone
    std::size_t clips = 0;
};
[[nodiscard]] bool import_hand_library(const HandImport& request, HandImportResult& result, std::string& error);
[[nodiscard]] core::json::Value hand_import_to_json(const HandImportResult& r);

}  // namespace jage::animation

JAGE_FP_STRICT_END
