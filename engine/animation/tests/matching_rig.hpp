// A pose database of loops and of the takes between them, which move as a character motor with its default speeds does.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/animation/animator.hpp"
#include "jage/animation/motion_matching.hpp"
#include "jage/animation/system.hpp"

namespace matching_rig {

namespace an = jage::animation;

constexpr std::uint64_t kDatabase = 0x7d40;
constexpr std::uint32_t kGround = 1, kAir = 2, kStand = 4;
constexpr std::array<float, 3> kHorizons{0.2f, 0.5f, 1.0f};
enum Take : std::int32_t { Idle, Walk, Run, Sprint, Left, Right, Start, Stop, Reversal, Turn, Jump, Takes };

inline an::Skeleton biped() {
    an::Skeleton s;
    s.names = {"root", "Hips", "Spine", "Head", "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "RightUpperLeg", "RightLowerLeg", "RightFoot"};
    s.parents = {-1, 0, 1, 2, 1, 4, 5, 1, 7, 8};
    const auto at = [](float x, float y) { return an::Bone{{x, y, 0}, {}, {1, 1, 1}}; };
    s.rest = {an::Bone{}, at(0, 0.88f), at(0, 0.3f), at(0, 0.35f), at(0.1f, 0), at(0, -0.44f), at(0, -0.44f), at(-0.1f, 0), at(0, -0.44f), at(0, -0.44f)};
    return s;
}

// Velocity along x and z in m/s and facing in degrees, both by time; without a rig every bone keeps its own error bound.
template <class Velocity, class Facing>
an::Clip take(const an::Skeleton* rig, const char* name, float duration, bool loop, Velocity velocity, Facing facing, float swing = 0) {
    an::ClipSource src;
    src.name = name;
    src.duration = duration;
    src.sample_rate = 60;
    src.root_bone = "root";
    src.settings.loop = loop;
    an::BoneCurves root;
    root.bone = "root";
    root.has_t = root.has_r = true;
    float x = 0, z = 0;
    const int frames = static_cast<int>(std::lround(duration * 60));
    for (int k = 0; k <= frames; ++k) {
        const float t = static_cast<float>(k) / 60;
        const auto v = velocity(t);
        if (k > 0) x += v[0] / 60, z += v[1] / 60;
        const an::Quat q = an::qaxis_angle({0, 1, 0}, facing(t) * 0.01745329252f);
        const float place[] = {x, 0, z}, slope[] = {v[0], 0, v[1]}, turned[] = {q.x, q.y, q.z, q.w};
        for (std::size_t c = 0; c < 3; ++c) root.t[c].keys.push_back({t, place[c], slope[c], slope[c], false});
        for (std::size_t c = 0; c < 4; ++c) root.r[c].keys.push_back({t, turned[c], 0, 0, false});
    }
    src.bones.push_back(root);
    // the legs swing by `swing` radians, one stride a take
    for (const char* leg : {"LeftUpperLeg", "RightUpperLeg"}) {
        if (!(swing > 0)) break;
        an::BoneCurves bone;
        bone.bone = leg;
        bone.has_r = true;
        const float side = leg[0] == 'L' ? swing : -swing;
        for (int k = 0; k <= frames; ++k) {
            const an::Quat q = an::qaxis_angle({1, 0, 0}, side * std::sin(6.2831853f * static_cast<float>(k) / static_cast<float>(frames) + 1));
            const float turned[] = {q.x, q.y, q.z, q.w};
            for (std::size_t c = 0; c < 4; ++c) bone.r[c].keys.push_back({static_cast<float>(k) / 60, turned[c], 0, 0, false});
        }
        src.bones.push_back(bone);
    }
    return an::compress(src, an::Compression{}, rig);
}

// The start take may leave out its last `start_end` seconds.
inline an::PoseDatabase database(float start_end = 0) {
    const an::Skeleton rig = biped();
    using V = std::array<float, 2>;
    const auto ahead = [](float) { return 0.0f; };
    const auto loop = [&](const char* name, float x, float z) { return take(&rig, name, 1, true, [=](float) { return V{x, z}; }, ahead); };
    std::vector<an::Clip> clips{loop("idle", 0, 0), loop("walk", 0, 2), loop("run", 0, 4), loop("sprint", 0, 6), loop("left", 4, 0), loop("right", -4, 0)};
    clips.push_back(take(&rig, "start", 1, false, [](float t) { return V{0, std::min(4.0f, 16 * t)}; }, ahead));
    clips.push_back(take(&rig, "stop", 1, false, [](float t) { return V{0, std::max(0.0f, 4 - 16 * t)}; }, ahead));
    clips.push_back(take(&rig, "reversal", 1, false, [](float t) { return V{0, std::max(-4.0f, 4 - 16 * t)}; },
                         [](float t) { return std::clamp(540 * (t - 0.25f), 0.0f, 180.0f); }));
    clips.push_back(take(&rig, "turn", 2, true, [](float) { return V{0, 0}; }, [](float t) { return 180 * t; }));
    clips.push_back(loop("jump", 0, 4));
    an::PoseDbDocument doc;
    doc.name = "takes";
    doc.horizons = kHorizons;
    doc.tags = {"ground", "air", "stand"};
    std::vector<const an::Clip*> all;
    for (std::int32_t i = 0; i < Takes; ++i) {
        all.push_back(&clips[static_cast<std::size_t>(i)]);
        const bool stands = i == Idle || i == Start || i == Stop || i == Turn;
        doc.clips.push_back({"0000000000000001", i == Jump ? kAir : stands ? kGround | kStand : kGround, i < Start || i > Reversal, 0, 0, i == Start ? start_end : 0});
    }
    an::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    if (!an::build_pose_database(doc, rig, nullptr, all, db, warnings, error)) std::printf("    no pose database: %s\n", error.c_str());
    return db;
}

inline void register_assets(float start_end = 0) {
    an::reset_system();
    an::link_animation_components();
    an::register_pose_database(kDatabase, database(start_end));
}

}  // namespace matching_rig
