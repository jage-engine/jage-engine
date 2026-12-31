#pragma once
#include <string>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// A mapped body as contacts read it: its limbs, the points that touch, its floor and its size.
namespace jage::animation::detail {

struct Limb {
    std::string id;       // the marker suffix
    bool hand = false;
    int end = -1;         // the foot or hand bone
    int toes = -1;
    Vec3 heel, ball;      // in the end bone's rest frame, in metres of the model
    Vec3 tip;             // of the toes, in the toes bone's frame, or the end bone's
    Vec3 palm;            // in the hand bone's frame
};
struct Body {
    std::vector<Limb> limbs;
    std::vector<std::pair<std::string, int>> joints;  // slot and bone of every joint a change may turn, parent first
    std::vector<std::string> kinds;                   // the profile kind of each joint
    int hips = -1, chest = -1;
    float size = 1;       // hips above the floor at rest
    float floor = 0;
    Vec3 forward{0, 0, 1};
    [[nodiscard]] const Limb* limb(std::string_view id, bool hand) const noexcept;
};
[[nodiscard]] Body make_body(const Avatar& avatar);

// a point of a bone in model space
[[nodiscard]] inline Vec3 point_of(const Pose& model, int bone, Vec3 local) noexcept {
    const Bone& b = model[static_cast<std::size_t>(bone)];
    return add(b.t, qrotate(b.r, local));
}

}  // namespace jage::animation::detail

JAGE_FP_STRICT_END
