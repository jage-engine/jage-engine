#include "jage/physics/ragdoll.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string_view>

#include "jage/core/profiler.hpp"

namespace jage::physics {
namespace {
namespace an = animation;

bool finite3(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool physical(std::string_view kind) {
    return kind != "socket" && kind != "control" && kind != "finger" && kind != "root" && kind != "toes";
}
float volume(const Collider& c) {
    constexpr float quarter = 0.785398163f;
    if (c.shape == ShapeKind::Box) return c.size.x * c.size.y * c.size.z / quarter;
    return c.size.x * c.size.x * (c.size.y - c.size.x / 3.0f);
}
// Scales the masses to their sum and gives every joint the friction of a relaxed one, by the weight below it.
void weigh(std::vector<RagdollPart>& parts, float mass, float total) {
    std::vector<float> below(parts.size(), 0.0f);
    for (std::size_t i = parts.size(); i-- > 0;) {
        parts[i].body.mass = mass * (parts[i].body.mass / total);
        below[i] += parts[i].body.mass;
        if (parts[i].parent < 0) continue;
        below[static_cast<std::size_t>(parts[i].parent)] += below[i];
        parts[i].joint.friction = 0.3f * below[i];
    }
}
bool trunk(std::string_view kind) {
    return kind == "hips" || kind == "spine" || kind == "chest" || kind == "upper_chest";
}
// Where a limb of an upright rig can go: the middle of its cone, the cone and the twist to either side in degrees.
struct Range { Vec3 middle; float cone, twist; };
Range range_of(std::string_view kind, Vec3 rest, Vec3 forward, Vec3 out) {
    const Vec3 up{0, 1, 0};
    if (kind == "upper_arm") return {an::normalize(an::add(an::add(an::mul(out, 0.6f), an::mul(forward, 0.55f)), an::mul(up, -0.35f))), 90, 60};
    if (kind == "upper_leg") return {an::normalize(an::sub(an::mul(forward, 0.7f), up)), 60, 35};
    if (trunk(kind)) return {an::normalize(an::add(rest, an::mul(forward, 0.14f))), 20, 12};
    return {rest, 55, 30};
}
}  // namespace

bool build_ragdoll(const an::Avatar& avatar, float mass, std::vector<RagdollPart>& parts, std::string& error,
                    const an::Profile* profile) {
    JAGE_PROFILE_ZONE("physics.ragdoll", "physics");
    auto fail = [&](std::string reason) { error = std::move(reason); return false; };
    if (!std::isfinite(mass) || mass <= 0 || mass > 1000000) return fail("ragdoll mass must be positive and at most 1000000 kg");
    if (!profile) profile = an::builtin_profile(avatar.profile);
    if (!profile || profile->name != avatar.profile) return fail("unknown avatar profile: " + avatar.profile);
    const auto& sk = avatar.skeleton;
    if (sk.size() != sk.parents.size() || sk.size() != sk.rest.size() || sk.size() > 65536) return fail("invalid avatar skeleton");
    std::map<std::string, std::size_t> names;
    an::Pose rest(sk.size());
    for (std::size_t i = 0; i < sk.size(); ++i) {
        const auto& name = sk.names[i];
        auto [entry, unique] = names.emplace(name, i);
        if (!unique) entry->second = sk.size();
        const int parent = sk.parents[i];
        if (parent < -1 || parent >= static_cast<int>(i)) return fail("invalid parent of " + name);
        auto local = sk.rest[i];
        const float norm = an::qdot(local.r, local.r);
        if (!std::isfinite(norm) || norm < 1e-10f) return fail("invalid rotation of " + name);
        local.r = an::qnormalize(local.r);
        auto& b = rest[i];
        b = parent < 0 ? local : an::compose(rest[static_cast<std::size_t>(parent)], local);
        b.r = an::qnormalize(b.r);
        if (!finite3(b.t) || !finite3(b.s) || b.s.x <= 0 || b.s.y <= 0 || b.s.z <= 0 || an::length(b.t) > 100000)
            return fail("invalid rest transform of " + name);
    }
    std::vector<const an::ProfileSlot*> slots(sk.size());
    std::set<std::string> mapped;
    for (const auto& binding : avatar.map) {
        const int index = profile->slot(binding.slot);
        if (index < 0) return fail("unknown avatar slot: " + binding.slot);
        const auto& slot = profile->slots[static_cast<std::size_t>(index)];
        if (!physical(slot.kind) || binding.bone.empty()) continue;
        const auto bone = names.find(binding.bone);
        if (bone == names.end()) return fail("missing bone: " + binding.bone);
        if (bone->second == sk.size()) return fail("ambiguous ragdoll bone: " + binding.bone);
        if (!mapped.insert(binding.slot).second || slots[bone->second]) return fail("duplicate ragdoll mapping: " + binding.slot);
        slots[bone->second] = &slot;
    }
    std::vector<RagdollPart> result;
    std::vector<std::size_t> bones;
    std::vector<int> nearest(sk.size(), -1);
    std::vector<int> tips;
    float longest = 0;
    for (std::size_t i = 0; i < sk.size(); ++i) {
        const int parent = sk.parents[i] < 0 ? -1 : nearest[static_cast<std::size_t>(sk.parents[i])];
        nearest[i] = parent;
        if (!slots[i]) continue;
        if (parent < 0 && !bones.empty()) return fail("disconnected mapped bone: " + sk.names[i]);
        if (parent >= 0) {
            const auto p = static_cast<std::size_t>(parent);
            const float distance = an::length(an::sub(rest[i].t, rest[bones[p]].t));
            if (distance < 0.001f) continue;
            longest = std::max(longest, distance);
            if (tips[p] < 0 || (trunk(slots[bones[p]]->kind) && (trunk(slots[i]->kind) || slots[i]->kind == "neck")))
                tips[p] = static_cast<int>(i);
        }
        nearest[i] = static_cast<int>(result.size());
        bones.push_back(i);
        tips.push_back(-1);
        auto& part = result.emplace_back();
        part.bone = sk.names[i];
        part.parent = parent;
        part.transform = scene::Transform::from_position_rotation(rest[i].t, rest[i].r);
        part.bone_scale = rest[i].s;
    }
    if (result.size() < 2) return fail("map at least two connected bones with distinct positions");
    float total = 0;
    const Vec3 forward = an::facing(avatar), left = an::cross({0, 1, 0}, forward);
    bool upright = false;
    for (std::size_t i = 0; i < result.size(); ++i) {
        if (slots[bones[i]]->kind != "head") continue;
        const Vec3 spine = an::sub(rest[bones[i]].t, rest[bones.front()].t);
        upright = spine.y > 2 * std::sqrt(spine.x * spine.x + spine.z * spine.z);
    }
    for (std::size_t i = 0; i < result.size(); ++i) {
        auto& part = result[i];
        const auto& bone = rest[bones[i]];
        const auto kind = std::string_view(slots[bones[i]]->kind);
        const Quat inv = an::qconj(bone.r);
        const Vec3 segment = tips[i] < 0 ? Vec3{} : an::sub(rest[static_cast<std::size_t>(tips[i])].t, bone.t);
        const float span = an::length(segment);
        auto& shape = part.collider;
        // the trunk of an upright rig is as thick between two near bones as between two far ones
        const bool thick = upright && trunk(kind) && span < longest * 0.5f;
        const float width = thick ? longest * 0.5f : span > 0 ? std::min(span * 0.9f, longest * (trunk(kind) ? 0.54f : 0.27f))
                                                              : longest * (kind == "head" ? 0.45f : 0.19f);
        shape.shape = span > 0 ? ShapeKind::Capsule : ShapeKind::Sphere;
        shape.size = {width, thick ? 1.1f * width : span > 0 ? span : width, width};
        shape.center = an::qrotate(inv, an::mul(segment, 0.5f));
        if (span > 0) shape.rotation = an::qfrom_to({0, 1, 0}, an::normalize(shape.center));
        part.body.mass = volume(shape);
        part.body.linear_damping = 0.2f;
        part.body.angular_damping = 0.5f;
        total += part.body.mass;
        if (part.parent < 0) continue;
        const auto& parent = rest[bones[static_cast<std::size_t>(part.parent)]];
        const auto delta = an::sub(bone.t, parent.t);
        auto& joint = part.joint;
        joint.anchor_b = an::qrotate(an::qconj(parent.r), delta);
        const bool hinge = kind == "lower_arm" || kind == "lower_leg";
        joint.kind = hinge ? JointKind::Hinge : JointKind::SwingTwist;
        Vec3 axis = an::normalize(span > 0 ? segment : delta);
        const Vec3 out = an::dot(an::sub(bone.t, rest[bones.front()].t), left) < 0 ? an::mul(left, -1) : left;
        const Range range = upright ? range_of(kind, axis, forward, out) : Range{axis, trunk(kind) ? 25.0f : 55.0f, 30};
        joint.limit_min = hinge ? -10.0f : -range.twist;
        joint.limit_max = hinge ? 135.0f : range.twist;
        joint.swing_limit = range.cone;
        if (hinge) {
            const Vec3 bend = kind == "lower_leg" ? an::mul(forward, -1) : forward;
            Vec3 flex = an::cross(axis, bend);
            if (an::length(flex) < 0.001f) flex = an::cross(axis, std::abs(axis.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0});
            axis = an::normalize(flex);
        }
        const Quat frame = an::qfrom_to({1, 0, 0}, axis);
        joint.rotation_a = an::qmul(inv, frame);
        joint.rotation_b = an::qmul(an::qconj(parent.r), hinge ? frame : an::qmul(an::qfrom_to(axis, range.middle), frame));
    }
    weigh(result, mass, total);
    core::counter("ragdoll.bodies", "physics", static_cast<std::int64_t>(result.size()));
    parts = std::move(result);
    return true;
}

void fit_ragdoll(std::vector<RagdollPart>& parts, std::span<const std::vector<assets::SkinSpot>> skin) {
    JAGE_PROFILE_ZONE("physics.ragdoll", "physics");
    float mass = 0, total = 0;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        auto& part = parts[i];
        auto& shape = part.collider;
        mass += part.body.mass;
        std::vector<assets::SkinSpot> spots;
        if (i < skin.size()) spots = skin[i];
        for (auto& s : spots) s.at = {s.at.x * part.bone_scale.x, s.at.y * part.bone_scale.y, s.at.z * part.bone_scale.z};
        const Vec3 along = an::qrotate(shape.rotation, {0, 1, 0});
        const assets::Vec3 segment{along.x, along.y, along.z};
        const auto fit = assets::skin_section(spots, 0.9f, 0.7f, shape.shape == ShapeKind::Capsule ? &segment : nullptr);
        const float length = fit.to - fit.from, width = 2 * fit.round;
        const float across = fit.side_to - fit.side_from, deep = fit.depth_to - fit.depth_from;
        // a part of the trunk is no longer than it is thick: round from its front over its top to its back, and wider than that
        const bool squat = length <= 1.1f * width && fit.wide <= 1.6f * fit.flat, broad = !squat && fit.wide > 1.25f * fit.flat;
        if (fit.area > 0 && std::min({across, deep, width}) > 0.01f && length > 0.01f) {
            const Vec3 way{fit.way.x, fit.way.y, fit.way.z}, depth{fit.depth.x, fit.depth.y, fit.depth.z};
            Vec3 side{fit.side.x, fit.side.y, fit.side.z};
            shape.center = an::add({fit.middle.x, fit.middle.y, fit.middle.z}, an::mul(way, (fit.from + fit.to) * 0.5f));
            const auto between = [&] { return an::add(an::mul(side, (fit.side_from + fit.side_to) * 0.5f), an::mul(depth, (fit.depth_from + fit.depth_to) * 0.5f)); };
            if (squat) {
                shape.center = an::add(shape.center, between());
                const float longer = std::max(across, deep), thick = std::min(across, deep);
                shape.shape = longer > 1.1f * thick ? ShapeKind::Capsule : ShapeKind::Sphere;
                shape.rotation = an::qfrom_to({0, 1, 0}, across >= deep ? side : depth);
                shape.size = {thick, shape.shape == ShapeKind::Capsule ? longer : thick, thick};
            } else if (broad) {
                shape.center = an::add(shape.center, between());
                const Quat up = an::qfrom_to({0, 1, 0}, way);
                const Vec3 x = an::qrotate(up, {1, 0, 0});
                if (an::dot(x, side) < 0) side = an::mul(side, -1);
                shape.shape = ShapeKind::Box;
                shape.rotation = an::qnormalize(an::qmul(an::qfrom_to(x, side), up));
                shape.size = {2 * fit.wide, length, 2 * fit.flat};
            } else {
                shape.shape = length > 1.1f * width ? ShapeKind::Capsule : ShapeKind::Sphere;
                shape.rotation = an::qfrom_to({0, 1, 0}, way);
                shape.size = {width, shape.shape == ShapeKind::Capsule ? length : width, width};
            }
        }
        part.body.mass = volume(shape);
        total += part.body.mass;
    }
    weigh(parts, mass, total);
}
}  // namespace jage::physics
