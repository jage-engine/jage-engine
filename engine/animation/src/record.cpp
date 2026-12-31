#include "jage/animation/record.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>

#include "jage/animation/system.hpp"
#include "jage/scene/transform.hpp"

namespace jage::animation {
namespace {

// the animator at full quality wherever the viewer is, until the recording ends
struct FullQuality {
    ecs::World& w;
    ecs::Entity settings;
    std::optional<AnimationBudget> before;
    FullQuality(ecs::World& world, ecs::Entity animator) : w(world) {
        ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<AnimationBudget>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count && !settings.valid(); ++r) if (v.enabled(r)) settings = v.entities()[r];
        if (settings.valid()) before = *w.get_read<AnimationBudget>(settings);
        else settings = w.create<AnimationBudget>();
        w.get<AnimationBudget>(settings)->local_player.id = animator.id();
    }
    ~FullQuality() {
        if (before) *w.get<AnimationBudget>(settings) = *before;
        else w.destroy(settings);
    }
    FullQuality(const FullQuality&) = delete;
    FullQuality& operator=(const FullQuality&) = delete;
};

void add_key(Curve& c, float time, float value) {
    if (!c.keys.empty()) {
        CurveKey& last = c.keys.back();
        const float slope = time > last.time ? (value - last.value) / (time - last.time) : 0.0f;
        last.out_slope = slope;
        c.keys.push_back({time, value, slope, 0, false});
    } else c.keys.push_back({time, value, 0, 0, false});
}

bool moves(const Curve& c, float rest) { return std::any_of(c.keys.begin(), c.keys.end(), [rest](const CurveKey& k) { return std::abs(k.value - rest) > 1e-6f; }); }
// one key says as much as a row of equal ones
void fold(Curve& c) { if (!moves(c, c.keys.front().value)) { c.keys.resize(1); c.keys[0].out_slope = 0; } }

}  // namespace

bool record_clip(ecs::World& w, ecs::Entity e, float seconds, float rate, ClipSource& out, std::string& error) {
    if (!w.alive(e) || !w.has<Animator>(e)) { error = "the entity has no Animator"; return false; }
    if (!(rate >= 1 && rate <= 240) || !(seconds > 0 && seconds <= 600)) { error = "a recording takes 1 to 240 frames a second and at most 600 seconds"; return false; }
    const auto steps = static_cast<std::uint32_t>(std::max(1.0f, std::round(seconds * rate)));
    const double step = static_cast<double>(seconds) / static_cast<double>(steps);
    const FullQuality full(w, e);
    scene::TransformSystem transforms;
    std::vector<std::string> issues;
    Skeleton rig;
    std::vector<std::array<Curve, 10>> curves;
    for (std::uint32_t f = 0; f <= steps; ++f) {
        tick_world(w, f == 0 ? 0.0 : step);
        (void)transforms.update(w);
        present_world(w, 1, f == 0 ? 0.0f : static_cast<float>(step));
        if (f == 0) {
            const auto def = definition_of(w, e, &issues);
            if (def) rig = def->skeleton;
            constexpr std::uint64_t kMostPoses = 2'000'000;  // 400 MB of keys
            if (const std::uint64_t frames = std::uint64_t{steps} + 1; frames * rig.size() > kMostPoses) {
                error = "the recording is too long: " + std::to_string(frames) + " frames of " + std::to_string(rig.size()) + " bones, at most " + std::to_string(kMostPoses / rig.size()) + " frames for this rig";
                return false;
            }
            curves.resize(rig.size());
            for (auto& bone : curves) for (Curve& c : bone) c.keys.reserve(std::size_t{steps} + 1);
        }
        const Pose pose = last_pose(w, e);
        if (rig.size() == 0 || pose.size() != rig.size()) { error = issues.empty() ? "the animator shows no pose" : issues.front(); return false; }
        const float t = static_cast<float>(step * static_cast<double>(f));
        for (std::size_t b = 0; b < pose.size(); ++b) {
            Quat r = pose[b].r;
            auto& c = curves[b];
            const Quat last = f == 0 ? rig.rest[b].r : Quat{c[3].keys.back().value, c[4].keys.back().value, c[5].keys.back().value, c[6].keys.back().value};
            if (qdot(last, r) < 0) r = {-r.x, -r.y, -r.z, -r.w};
            const std::array<float, 10> v{pose[b].t.x, pose[b].t.y, pose[b].t.z, r.x, r.y, r.z, r.w, pose[b].s.x, pose[b].s.y, pose[b].s.z};
            for (std::size_t k = 0; k < v.size(); ++k) add_key(c[k], t, v[k]);
        }
    }
    out.duration = seconds;
    out.sample_rate = rate;
    out.bones.clear();
    for (std::size_t b = 0; b < curves.size(); ++b) {
        auto& c = curves[b];
        const Bone& rest = rig.rest[b];
        BoneCurves bone;
        bone.bone = rig.names[b];
        bone.has_t = moves(c[0], rest.t.x) || moves(c[1], rest.t.y) || moves(c[2], rest.t.z);
        bone.has_r = moves(c[3], rest.r.x) || moves(c[4], rest.r.y) || moves(c[5], rest.r.z) || moves(c[6], rest.r.w);
        bone.has_s = moves(c[7], rest.s.x) || moves(c[8], rest.s.y) || moves(c[9], rest.s.z);
        if (!bone.has_t && !bone.has_r && !bone.has_s) continue;
        for (Curve& k : c) fold(k);
        if (bone.has_t) for (std::size_t k = 0; k < 3; ++k) bone.t[k] = std::move(c[k]);
        if (bone.has_r) for (std::size_t k = 0; k < 4; ++k) bone.r[k] = std::move(c[k + 3]);
        if (bone.has_s) for (std::size_t k = 0; k < 3; ++k) bone.s[k] = std::move(c[k + 7]);
        out.bones.push_back(std::move(bone));
    }
    return true;
}

}  // namespace jage::animation
