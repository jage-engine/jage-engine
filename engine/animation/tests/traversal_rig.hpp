// The rig, clips and graph of the traversal tests, for every suite that runs an action.
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/animation/animator.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/traversal.hpp"
#include "jage/core/json.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"

namespace traversal_rig {

namespace an = jage::animation;
namespace ph = jage::physics;
namespace j = jage::core::json;

constexpr std::uint64_t kAvatar = 0x7d01, kIdle = 0x7d10, kStep = 0x7d11, kVault = 0x7d12, kMantle = 0x7d13, kGraph = 0x7d20, kDatabase = 0x7d30;

// the biped of the warp tests: facing +z, its left at +x, the hips 0.9 m up, the shoulders at 1.4 m
inline an::Skeleton biped() {
    an::Skeleton s;
    s.names = {"root", "Hips", "Spine", "Chest", "Head", "LeftUpperArm", "LeftLowerArm", "LeftHand", "RightUpperArm", "RightLowerArm", "RightHand",
               "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "RightUpperLeg", "RightLowerLeg", "RightFoot"};
    s.parents = {-1, 0, 1, 2, 3, 3, 5, 6, 3, 8, 9, 1, 11, 12, 1, 14, 15};
    auto at = [](float x, float y, float z) { return an::Bone{{x, y, z}, {}, {1, 1, 1}}; };
    s.rest = {at(0, 0, 0), at(0, 0.9f, 0), at(0, 0.15f, 0), at(0, 0.2f, 0), at(0, 0.3f, 0), at(0.18f, 0.15f, 0), at(0, -0.28f, 0.02f), at(0, -0.27f, -0.02f),
              at(-0.18f, 0.15f, 0), at(0, -0.28f, 0.02f), at(0, -0.27f, -0.02f), at(0.1f, 0, 0), at(0, -0.42f, 0.02f), at(0, -0.4f, -0.02f),
              at(-0.1f, 0, 0), at(0, -0.42f, 0.02f), at(0, -0.4f, -0.02f)};
    return s;
}

inline an::Clip fixture_clip(const char* file, const an::Skeleton& rig) {
    std::string text, error;
    an::ClipSource src;
    j::Value v;
    j::ParseError pe;
    if (!jage::platform::read_text(std::string(JAGE_ANIMATION_FIXTURES) + "/traversal/" + file, text) || !j::parse(text, v, pe) || !an::clip_from_json(v, src, error))
        std::printf("    cannot load %s %s\n", file, error.c_str());
    return an::compress(src, an::Compression{}, &rig);
}

// a one-second loop whose root travels along +z
inline an::Clip travel_clip(const an::Skeleton& rig, const char* name, float speed) {
    an::ClipSource src;
    src.name = name;
    src.duration = 1;
    src.sample_rate = 30;
    src.root_bone = "root";
    src.settings.loop = true;
    an::BoneCurves root;
    root.bone = "root";
    root.has_t = true;
    for (int c = 0; c < 3; ++c)
        for (int k = 0; k <= 1; ++k) root.t[c].keys.push_back(c == 2 ? an::CurveKey{static_cast<float>(k), speed * static_cast<float>(k), speed, speed, false} : an::CurveKey{static_cast<float>(k), 0, 0, 0, false});
    src.bones.push_back(root);
    return an::compress(src, an::Compression{}, &rig);
}

inline an::Graph graph() {
    struct StateClip { std::uint64_t clip; const char* name; };
    const StateClip list[] = {{kIdle, "Idle"}, {kStep, "Step"}, {kVault, "Vault"}, {kMantle, "Mantle"}};
    an::Graph g;
    g.name = "Traversal";
    an::Layer l;
    l.name = "Base Layer";
    an::Machine m;
    m.name = l.name;
    m.path = l.name;
    for (const StateClip& sc : list) {
        char id[17];
        std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(sc.clip));
        g.motions.push_back(an::Motion{sc.name, id, an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
        an::State s;
        s.name = sc.name;
        s.path = std::string("Base Layer.") + sc.name;
        s.motion = static_cast<int>(g.motions.size() - 1);
        m.states.push_back(static_cast<int>(l.states.size()));
        l.states.push_back(s);
    }
    m.default_state = 0;
    l.machines.push_back(m);
    g.layers.push_back(l);
    an::Graph resolved;
    std::vector<std::string> issues;
    (void)an::graph_from_json(an::graph_to_json(g), resolved, issues);
    return resolved;
}

inline void register_assets() {
    an::reset_system();
    an::link_animation_components();
    an::link_traversal_components();
    ph::link_physics_components();
    const an::Skeleton rig = biped();
    an::Avatar avatar;
    avatar.name = "biped";
    avatar.skeleton = rig;
    an::register_avatar(kAvatar, avatar);
    an::register_clip(kIdle, travel_clip(rig, "Idle", 0));
    an::register_clip(kStep, fixture_clip("step.clip.json", rig));
    an::register_clip(kVault, fixture_clip("vault.clip.json", rig));
    an::register_clip(kMantle, fixture_clip("mantle.clip.json", rig));
    an::register_graph(kGraph, graph());
}

}  // namespace traversal_rig
