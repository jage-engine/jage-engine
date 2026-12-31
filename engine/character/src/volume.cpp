#include "jage/character/volume.hpp"

#include <algorithm>
#include <cmath>
#include <tuple>

#include "jage/animation/pose.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"

using jage::character::CharacterVolume;
using jage::character::CharacterVolumeMode;

JAGE_ENUM(CharacterVolumeMode, {"Crouch", 0}, {"Climb", 1});

JAGE_COMPONENT_IMPL(CharacterVolume, 1) {
    b.doc("a box that crouches a third-person character inside it or lets it climb the wall at its +Z face (manual 35)");
    JAGE_FIELD(mode).doc("Crouch: the short capsule while the feet are inside; Climb: a wall, ladder or net to climb");
    JAGE_FIELD(size).range(0.01, 100000).doc("full extents in metres in the entity's space; Climb: +Z points into the wall, +Y is the way up");
    JAGE_FIELD(center).doc("the box's middle in the entity's space");
    JAGE_FIELD(priority).doc("of overlapping volumes of one mode the higher one rules, then the nearer face; then the place, size and settings decide");
    JAGE_FIELD(speed).range(0, 100).doc("metres per second inside, 0 keeps the character's crouch_speed or climb_speed; Crouch: at most its walk_speed");
    JAGE_FIELD(exit_top).doc("Climb: the top leads onto the floor behind it, both ways");
    JAGE_FIELD(exit_bottom).doc("Climb: climbing down ends on a floor or below the box");
    JAGE_FIELD(exit_sides).doc("Climb: moving past a side lets go");
    JAGE_FIELD(exit_jump).doc("Climb: a jump leaps off, away from the wall");
    JAGE_FIELD(exit_drop).doc("Climb: a crouch request lets go");
}

namespace jage::character {
namespace {

using schema::Vec3;

bool finite(Vec3 v) noexcept { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

// The volume's matrix with its moving body where physics has it, which a replay poses apart from the Transform.
scene::Mat4 placed(ecs::World& w, ecs::Entity e, ecs::Entity body) {
    const auto pose = body.valid() ? physics::body_state(w, body) : physics::BodyState{};
    if (!pose.exists) return scene::world_matrix(w, e);
    scene::Mat4 chain;
    for (ecs::Entity at = e; at.valid() && at != body; at = ecs::parent_of(w, at))
        if (const auto* t = w.get_read<scene::Transform>(at)) chain = scene::local_matrix(*t) * chain;
    Vec3 scale{1, 1, 1};
    for (ecs::Entity at = body; at.valid(); at = ecs::parent_of(w, at))
        if (const auto* t = w.get_read<scene::Transform>(at)) scale = {scale.x * t->scale.x, scale.y * t->scale.y, scale.z * t->scale.z};
    return scene::Mat4::trs(pose.position, pose.rotation, scale) * chain;
}

}  // namespace

Vec3 inside(const VolumeBox& box, Vec3 at) noexcept {
    const Vec3 d = animation::sub(at, box.origin);
    return {animation::dot(d, box.side), animation::dot(d, box.up), animation::dot(d, box.ahead)};
}

bool rules_before(const VolumeBox& a, const VolumeBox& b, Vec3 at) noexcept {
    const auto order = [&](const VolumeBox& v) {
        const float face = v.rule.mode == CharacterVolumeMode::Climb ? v.half.z - inside(v, at).z : 0.0f;
        const CharacterVolume& r = v.rule;
        const int exits = (r.exit_top ? 1 : 0) + (r.exit_bottom ? 2 : 0) + (r.exit_sides ? 4 : 0) + (r.exit_jump ? 8 : 0) + (r.exit_drop ? 16 : 0);
        return std::tuple(-static_cast<std::int64_t>(r.priority), face, v.origin.x, v.origin.y, v.origin.z, v.half.x, v.half.y, v.half.z, v.ahead.x, v.ahead.y, v.ahead.z, v.up.x, v.up.y, v.up.z, r.speed, exits);
    };
    return order(a) < order(b);
}

void VolumeSet::read(ecs::World& w, ecs::Query& query) {
    boxes_.clear();
    query.each_chunk([&](ecs::ChunkView& v) {
        const auto volumes = v.get_read<CharacterVolume>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            VolumeBox box;
            box.rule = volumes[i];
            const ecs::Entity e = v.entities()[i];
            if (const ecs::Entity body = physics::body_of(w, e); body.valid())
                if (const auto* rb = w.get_read<physics::RigidBody>(body); rb && rb->motion != physics::MotionType::Static) box.body = body;
            const scene::Mat4 m = placed(w, e, box.body);
            const Vec3 x{m.at(0, 0), m.at(1, 0), m.at(2, 0)}, y{m.at(0, 1), m.at(1, 1), m.at(2, 1)}, z{m.at(0, 2), m.at(1, 2), m.at(2, 2)};
            const float lx = animation::length(x), ly = animation::length(y), lz = animation::length(z);
            box.origin = m.transform_point(box.rule.center);
            box.half = animation::mul({box.rule.size.x * lx, box.rule.size.y * ly, box.rule.size.z * lz}, 0.5f);
            if (!(box.half.x > 0 && box.half.y > 0 && box.half.z > 0 && finite(box.half) && finite(box.origin))) continue;
            box.up = animation::mul(y, 1 / ly);
            box.ahead = animation::normalize(animation::sub(z, animation::mul(box.up, animation::dot(z, box.up))));
            box.side = animation::cross(box.up, box.ahead);
            boxes_.push_back(box);
        }
    });
    sort();
}

void VolumeSet::assign(std::span<const VolumeBox> boxes) {
    boxes_.assign(boxes.begin(), boxes.end());
    sort();
}

void VolumeSet::sort() {
    bounds_.clear();
    widest_ = 0;
    for (std::uint32_t i = 0; i < boxes_.size(); ++i) {
        const VolumeBox& b = boxes_[i];
        const auto over = [&](float x, float y, float z) { return std::abs(x) * b.half.x + std::abs(y) * b.half.y + std::abs(z) * b.half.z; };
        const Vec3 reach{over(b.side.x, b.up.x, b.ahead.x), over(b.side.y, b.up.y, b.ahead.y), over(b.side.z, b.up.z, b.ahead.z)};
        const Bounds bounds{animation::sub(b.origin, reach), animation::add(b.origin, reach), i};
        if (!finite(bounds.low) || !finite(bounds.high)) continue;
        widest_ = std::max(widest_, bounds.high.x - bounds.low.x);
        bounds_.push_back(bounds);
    }
    std::sort(bounds_.begin(), bounds_.end(), [](const Bounds& a, const Bounds& b) { return a.low.x != b.low.x ? a.low.x < b.low.x : a.box < b.box; });
}

}  // namespace jage::character
