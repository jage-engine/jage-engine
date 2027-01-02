#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/animation/clip.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"

JAGE_FP_STRICT_BEGIN

// Contacts of a clip (manual chapter 32, "Contacts and carrying a clip"): which part of a limb stands still when, stored as markers.
namespace jage::animation {

enum class ContactPart : std::uint8_t { Heel, Ball, Palm };
struct Contact {
    std::string limb;                    // "L" or "R"; a four-legged body: "FL", "FR", "BL", "BR"
    ContactPart part = ContactPart::Heel;
    float from = 0, to = 0;              // clip seconds, both belong to it; over a loop's end `to` is before `from`
    std::string on;                      // a palm: the avatar slot, bone or socket whose load it holds; empty: a place in the world
    [[nodiscard]] bool operator==(const Contact&) const = default;
};
// Whether the contact is in force at a clip time, and in `lap` whether that is after a loop's end.
[[nodiscard]] bool contact_at(const Contact& c, float time, int* lap = nullptr) noexcept;
[[nodiscard]] std::string contact_name(const Contact& c);  // "foot.L heel", "hand.R on LeftHand"

// The contacts the motion shows; none for an avatar without a built-in profile.
[[nodiscard]] std::vector<Contact> find_contacts(const Clip& clip, const Avatar& avatar);
// The speed of the body over the ground in metres per second: what an in-place clip's planted feet run back with, zero for a clip that travels itself.
[[nodiscard]] Vec3 ground_speed(const Clip& clip, const Avatar& avatar);

// Contacts as markers: plant.L and lift.L for the whole foot (what FootLock reads), plant.heel.L, plant.ball.L with their lift, hold.L and free.L
// with ":<slot, bone or socket>" behind for a load that one carries. A foot with plant and lift alone stands on heel and ball between them.
[[nodiscard]] bool is_contact_marker(std::string_view name) noexcept;
[[nodiscard]] bool has_contact_markers(const std::vector<ClipMarker>& markers) noexcept;
[[nodiscard]] std::vector<Contact> contacts_of(const std::vector<ClipMarker>& markers, float duration, bool loop);
// Replaces the contact markers with those of `contacts` and leaves the others.
void set_contacts(std::vector<ClipMarker>& markers, const std::vector<Contact>& contacts, float duration, bool loop);

// The contacts of a clip: those of its markers, else the ones its motion shows.
[[nodiscard]] std::vector<Contact> clip_contacts(const Clip& clip, const Avatar& avatar);
// The contacts "foot.L" or "hand.R" names at a clip time: heel and ball of the foot together.
[[nodiscard]] std::vector<std::size_t> contacts_named(const std::vector<Contact>& contacts, std::string_view limb, float time);

// What a clip does with its contacts, measured on the clip as the sampler plays it, also half way between two frames.
struct ContactCheck {
    Contact contact;
    float slip = 0;             // metres between the two farthest places the part has while it stands; a hold on a slot: in that bone's frame
    float low = 0, high = 0;    // metres above the floor
    float off = 0;              // metres to the place the source has it, when a source is given and the contact holds a load
};
struct JointCheck { std::string slot; float turn = 0, at = 0, source = 0; };  // the fastest turn in degrees a second and its time; `source`: the source clip's
struct FootCheck {
    std::string limb;
    float ankle_low = 0, ball_low = 0;  // minimum heights above the floor, in metres
    bool mapped_ball = false;
};
struct ClipCheck {
    std::vector<ContactCheck> contacts;
    std::vector<JointCheck> joints;
    std::vector<FootCheck> feet;
    Vec3 ground{};              // ground_speed
    float slip = 0, below = 0, above = 0, off = 0;  // the worst of the feet's slip, depth in the floor, height above it, and the palms' miss, in metres
    float below_at = 0;         // the clip time of the depth
    float turn = 0;             // the largest share of a joint's fastest turn in the source, 0 without a source
    std::string turn_slot;
};
struct ClipSide { const Clip* clip = nullptr; const Avatar* avatar = nullptr; };
[[nodiscard]] ClipCheck check_clip(ClipSide clip, const std::vector<Contact>& contacts, ClipSide source = {});
[[nodiscard]] core::json::Value check_to_json(const ClipCheck& check);
// {"limb": "foot.L", "part": "heel", "from": 0.1, "to": 0.4} and {"limb": "hand.L", "on": "RightHand", ...}
[[nodiscard]] core::json::Value contacts_to_json(const std::vector<Contact>& contacts);
[[nodiscard]] bool limb_from_name(std::string_view name, Contact& out);  // "foot.L", "hand.R", "foot.BL"

}  // namespace jage::animation

JAGE_FP_STRICT_END
