// The acceptance of the animation subsystem, one test per line (manual chapter 32, "Acceptance").
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "jage/animation/animator.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/constraint.hpp"
#include "jage/animation/loop_time.hpp"
#include "jage/animation/modifiers.hpp"
#include "jage/animation/movement.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/animation/override.hpp"
#include "jage/animation/parts.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/replication/components.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace jobs = jage::jobs;
namespace sc = jage::scene;
namespace sim = jage::sim;
namespace j = jage::core::json;

namespace {

std::string fixture(std::string_view name) { return jage::platform::join(JAGE_ANIMATION_FIXTURES, name); }

an::Avatar load_avatar(std::string_view name) {
    j::Value v;
    std::string error;
    an::Avatar a;
    if (!an::load_json_file(fixture(name), v, error) || !an::avatar_from_json(v, a, error)) std::printf("    %s\n", error.c_str());
    return a;
}

// The dungeon game's Idle, Walk and Attack resampled at 24 fps, as the character workshop exports them
std::vector<an::Clip> dungeon_clips(an::Skeleton& rig) {
    jage::assets::Model m;
    std::string error;
    std::vector<an::Clip> out;
    if (!an::load_model_file(fixture("adventurer.glb"), m, error)) { std::printf("    %s\n", error.c_str()); return out; }
    std::vector<int> joints;
    (void)an::skeleton_from_model(m, 0, rig, joints, error);
    for (std::size_t i = 0; i < m.clips.size(); ++i) {
        an::ClipSource src;
        if (!an::clip_from_model(m, i, src, error)) continue;
        src.sample_rate = 24;
        src.settings.loop = src.name != "Attack";
        out.push_back(an::compress(src, an::Compression{}, &rig));
    }
    return out;
}
const an::Clip* clip_named(const std::vector<an::Clip>& clips, std::string_view n) { for (const an::Clip& c : clips) if (c.name == n) return &c; return nullptr; }

std::string hex(std::uint64_t id) { char b[17]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(id)); return b; }

// a graph with one state per clip, the first the default; Speed > 0.5 walks, Attack fires the third
an::Graph locomotion_graph(std::span<const std::uint64_t> clip_ids, std::span<const char* const> names) {
    an::Graph g;
    g.name = "locomotion";
    g.parameters.push_back(an::Parameter{"Speed", an::ParameterType::Float, 0});
    g.parameters.push_back(an::Parameter{"Attack", an::ParameterType::Trigger, 0});
    an::Layer l;
    l.name = "Base Layer";
    an::Machine m;
    m.name = l.name;
    m.path = l.name;
    for (std::size_t i = 0; i < clip_ids.size(); ++i) {
        g.motions.push_back(an::Motion{names[i], hex(clip_ids[i]), an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
        an::State s;
        s.name = names[i];
        s.path = std::string("Base Layer.") + names[i];
        s.motion = static_cast<int>(i);
        l.states.push_back(s);
        m.states.push_back(static_cast<int>(i));
    }
    if (l.states.size() >= 2) {
        an::Transition go;
        go.destination = l.states[1].name;
        go.conditions.push_back(an::Condition{an::ConditionMode::Greater, "Speed", 0.5f, -1});
        go.duration = 0.2f;
        l.states[0].transitions.push_back(go);
        an::Transition back;
        back.destination = l.states[0].name;
        back.conditions.push_back(an::Condition{an::ConditionMode::Less, "Speed", 0.5f, -1});
        back.duration = 0.2f;
        l.states[1].transitions.push_back(back);
    }
    if (l.states.size() >= 3) {
        an::Transition hit;
        hit.destination = l.states[2].name;
        hit.conditions.push_back(an::Condition{an::ConditionMode::If, "Attack", 0, -1});
        hit.duration = 0.1f;
        m.any_state.push_back(hit);
        an::Transition done;
        done.destination = l.states[0].name;
        done.has_exit_time = true;
        done.exit_time = 0.9f;
        done.duration = 0.1f;
        l.states[2].transitions.push_back(done);
    }
    m.default_state = 0;
    l.machines.push_back(m);
    g.layers.push_back(l);
    an::Graph resolved;
    std::vector<std::string> issues;
    (void)an::graph_from_json(an::graph_to_json(g), resolved, issues);
    return resolved;
}

// The dungeon game's assets registered in memory: the adventurer's avatar, its clips and a graph over them
struct Library {
    an::Avatar avatar;
    std::vector<an::Clip> clips;
    std::uint64_t graph = 0x6a00, avatar_id = 0x6a01, clip_ids[3] = {0x6a10, 0x6a11, 0x6a12};
};
Library register_adventurer() {
    Library lib;
    an::reset_system();
    an::Skeleton rig;
    lib.clips = dungeon_clips(rig);
    lib.avatar = load_avatar("adventurer.avatar.json");
    const char* names[] = {"Idle", "Walk", "Attack"};
    for (int i = 0; i < 3; ++i) if (const an::Clip* c = clip_named(lib.clips, names[i])) an::register_clip(lib.clip_ids[i], *c);
    an::register_avatar(lib.avatar_id, lib.avatar);
    an::register_graph(lib.graph, locomotion_graph(lib.clip_ids, names));
    return lib;
}
ecs::Entity character(ecs::World& w, const Library& lib, jage::schema::Vec3 at) {
    const ecs::Entity e = w.create<an::Animator, sc::Transform, sc::LocalToWorld>();
    an::Animator* a = w.get<an::Animator>(e);
    a->graph.id = lib.graph;
    a->avatar.id = lib.avatar_id;
    w.get<sc::Transform>(e)->position = at;
    w.get<sc::LocalToWorld>(e)->value = sc::Mat4::translation(at.x, at.y, at.z);
    return e;
}

an::Vec3 model_pos(const an::Avatar& a, const an::Pose& model, std::string_view slot) {
    const int b = a.bone_of(slot);
    return b >= 0 ? model[static_cast<std::size_t>(b)].t : an::Vec3{};
}

}  // namespace

// The 24-bone rig with Idle, Walk and Attack at 24 fps plays on rigs of three naming styles through avatar mapping
// without renaming a bone.
JAGE_TEST(acceptance, dungeon_clips_play_on_rigs_of_three_naming_styles_through_avatar_mapping) {
    an::Skeleton source_rig;
    const std::vector<an::Clip> clips = dungeon_clips(source_rig);
    JAGE_CHECK(clips.size() == 3 && clip_named(clips, "Walk") != nullptr && clip_named(clips, "Walk")->sample_rate == 24);
    const an::Avatar source = load_avatar("adventurer.avatar.json");
    // the mapper reproduces the stored avatar from the rig alone
    const an::Avatar remapped = an::auto_map(source.skeleton, *an::builtin_profile("humanoid-24"));
    JAGE_CHECK(remapped.map.size() == source.map.size());
    for (const char* rig : {"numbered-rig", "prefix-rig", "suffix-rig"}) {
        const an::Avatar stored = load_avatar("naming-rigs/" + std::string(rig) + ".avatar.json");
        // the mapper's proposal from its topology, every bone keeps its name
        const an::Avatar target = an::auto_map(stored.skeleton, *an::builtin_profile("humanoid"));
        JAGE_CHECK(target.skeleton.names == stored.skeleton.names);
        for (const an::SlotBinding& b : stored.map) JAGE_CHECK(target.bone_of(b.slot) == stored.bone_of(b.slot));
        for (const std::string& issue : target.issues) JAGE_CHECK(issue.find("other side") == std::string::npos && issue.find("required") == std::string::npos);
        const an::Retarget r = an::make_retarget(source, target);
        for (const char* slot : {"Hips", "Spine", "Head", "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "RightUpperLeg", "RightLowerLeg", "RightFoot", "LeftUpperArm", "LeftLowerArm", "LeftHand", "RightUpperArm", "RightLowerArm", "RightHand"}) {
            bool paired = false;
            for (const auto& [s, t] : r.pairs) paired = paired || t == target.bone_of(slot);
            JAGE_CHECK(paired);
        }
        const an::Vec3 forward = an::facing(target);
        for (const an::Clip& clip : clips) {
            const an::ClipBinding bind = an::bind_clip(clip, source.skeleton);
            float lead_min = 1e9f, lead_max = -1e9f, hand_travel = 0, arm_down = 0;
            an::Vec3 hand0{};
            bool finite = true;
            for (std::uint32_t f = 0; f < clip.frames; ++f) {
                const float t = clip.duration * static_cast<float>(f) / static_cast<float>(std::max(1u, clip.frames - 1));
                an::Pose src = source.skeleton.rest, dst, model;
                an::sample(clip, bind, t, src);
                an::retarget(r, source.skeleton, target.skeleton, src, dst);
                target.skeleton.to_model(dst, model);
                for (const an::Bone& b : model) finite = finite && std::isfinite(b.t.x) && std::isfinite(b.t.y) && std::isfinite(b.t.z) && std::isfinite(b.r.w);
                // the feet's lead along the rig's facing, the right hand's travel, the left upper arm's direction
                const an::Vec3 lf = model_pos(target, model, "LeftFoot"), rf = model_pos(target, model, "RightFoot");
                const float lead = an::dot(an::sub(lf, rf), forward);
                lead_min = std::min(lead_min, lead);
                lead_max = std::max(lead_max, lead);
                const an::Vec3 hand = model_pos(target, model, "RightHand");
                if (f == 0) hand0 = hand;
                hand_travel = std::max(hand_travel, an::length(an::sub(hand, hand0)));
                const an::Vec3 arm = an::sub(model_pos(target, model, "LeftLowerArm"), model_pos(target, model, "LeftUpperArm"));
                if (f == 0) arm_down = arm.y / std::max(1e-6f, an::length(arm));
            }
            JAGE_CHECK(finite);
            // never a T-pose: the clips hold the arms down
            JAGE_CHECK(arm_down < -0.5f);
            if (clip.name == "Walk") JAGE_CHECK(lead_min < -0.1f * target.height && lead_max > 0.1f * target.height);  // the feet alternate
            if (clip.name == "Attack") JAGE_CHECK(hand_travel > 0.2f * target.height);
        }
    }
}

namespace {

// The UE5 Mannequin rigs of fixtures/ue5-mannequin (make_ue5_mannequin.py): T- and A-pose, glTF through the Bridge and FBX
constexpr const char* kUe5Rigs[] = {"ue5-mannequin/ue5-mannequin-tpose.gltf", "ue5-mannequin/ue5-mannequin-apose.gltf", "ue5-mannequin/ue5-mannequin-tpose.fbx", "ue5-mannequin/ue5-mannequin-apose.fbx"};

// the skin's joints and their ancestors, or with `all_nodes` every node (an FBX's end bones and the mesh node too)
an::Skeleton ue5_rig(std::string_view file, bool all_nodes = false) {
    jage::assets::Model m;
    std::string error;
    an::Skeleton rig;
    std::vector<int> joints;
    if (!an::load_model_file(fixture(file), m, error) || !an::skeleton_from_model(m, all_nodes ? -1 : 0, rig, joints, error)) std::printf("    %s: %s\n", std::string(file).c_str(), error.c_str());
    return rig;
}

// The humanoid slots of a UE5 Mannequin rig, as its bone names say
std::vector<std::pair<std::string, std::string>> ue5_expected_map() {
    std::vector<std::pair<std::string, std::string>> m = {{"Hips", "pelvis"}, {"Spine", "spine_01"}, {"Chest", "spine_02"}, {"UpperChest", "spine_05"}, {"Neck", "neck_01"}, {"Head", "head"}, {"Jaw", "jaw"}};
    for (const char* side : {"Left", "Right"}) {
        const std::string s = std::string(side) == "Left" ? "_l" : "_r", p = side;
        for (const auto& [slot, bone] : std::initializer_list<std::pair<const char*, const char*>>{{"Eye", "eye"}, {"UpperLeg", "thigh"}, {"LowerLeg", "calf"}, {"Foot", "foot"}, {"Toes", "ball"}, {"Shoulder", "clavicle"}, {"UpperArm", "upperarm"}, {"LowerArm", "lowerarm"}, {"Hand", "hand"}})
            m.emplace_back(p + slot, bone + s);
        for (const auto& [finger, bone] : std::initializer_list<std::pair<const char*, const char*>>{{"Thumb", "thumb"}, {"Index", "index"}, {"Middle", "middle"}, {"Ring", "ring"}, {"Little", "pinky"}}) {
            const char* parts[] = {"Proximal", "Intermediate", "Distal"};
            for (int i = 0; i < 3; ++i) m.emplace_back(p + finger + parts[i], std::string(bone) + "_0" + std::to_string(i + 1) + s);
        }
    }
    return m;
}

// A Y-up rig facing +z built from model positions: pelvis, three spine bones, a neck of `neck_bones` bones ending in the head,
// arms with two-bone fingers, legs; `correctives` adds leaves beside the spine, a corrective root at each elbow and knee.
an::Skeleton short_neck_rig(int neck_bones, bool correctives) {
    an::Skeleton rig;
    std::vector<an::Vec3> at;
    auto add = [&](std::string name, std::string_view parent, an::Vec3 p) {
        const int pi = rig.find(parent);
        rig.names.push_back(std::move(name));
        rig.parents.push_back(pi);
        rig.rest.push_back(an::Bone{pi >= 0 ? an::sub(p, at[static_cast<std::size_t>(pi)]) : p, {}, {1, 1, 1}});
        at.push_back(p);
    };
    add("pelvis", "", {0, 0.95f, 0});
    add("spine_01", "pelvis", {0, 1.0f, 0});
    add("spine_02", "spine_01", {0, 1.15f, 0});
    add("spine_03", "spine_02", {0, 1.30f, 0});
    std::string top = "spine_03";
    for (int i = 1; i < neck_bones; ++i) { const std::string n = "neck_0" + std::to_string(i); add(n, top, {0, 1.40f + 0.05f * static_cast<float>(i - 1), 0}); top = n; }
    add("head", top, {0, 1.40f + 0.05f * static_cast<float>(neck_bones - 1), 0});
    for (const char* s : {"_l", "_r"}) {
        const float x = std::string_view(s) == "_l" ? 1.0f : -1.0f;
        auto n = [&](const char* b) { return std::string(b) + s; };
        add(n("clavicle"), "spine_03", {0.03f * x, 1.38f, 0});
        add(n("upperarm"), n("clavicle"), {0.17f * x, 1.38f, 0});
        add(n("lowerarm"), n("upperarm"), {0.45f * x, 1.38f, 0});
        add(n("hand"), n("lowerarm"), {0.70f * x, 1.38f, 0});
        for (const auto& [finger, z] : std::initializer_list<std::pair<const char*, float>>{{"thumb", 0.04f}, {"index", 0.02f}, {"middle", 0.0f}}) {
            add(std::string(finger) + "_01" + s, n("hand"), {0.76f * x, 1.38f, z});
            add(std::string(finger) + "_02" + s, std::string(finger) + "_01" + s, {0.80f * x, 1.38f, z});
        }
        add(n("thigh"), "pelvis", {0.09f * x, 0.92f, 0});
        add(n("calf"), n("thigh"), {0.09f * x, 0.50f, 0});
        add(n("foot"), n("calf"), {0.09f * x, 0.08f, 0});
        add(n("ball"), n("foot"), {0.09f * x, 0.01f, 0.13f});
        if (!correctives) continue;
        add(n("spine_03_latissimus"), "spine_02", {0.12f * x, 1.20f, -0.04f});
        add(n("spine_03_latissimus_end"), n("spine_03_latissimus"), {0.12f * x, 1.22f, -0.04f});
        add(n("lowerarm_correctiveRoot"), n("lowerarm"), {0.45f * x, 1.38f, 0});
        add(n("lowerarm_in"), n("lowerarm_correctiveRoot"), {0.46f * x, 1.34f, 0});
        add(n("lowerarm_out"), n("lowerarm_correctiveRoot"), {0.46f * x, 1.42f, 0});
        add(n("calf_correctiveRoot"), n("calf"), {0.09f * x, 0.50f, 0});
        add(n("calf_knee"), n("calf_correctiveRoot"), {0.09f * x, 0.50f, 0.06f});
        add(n("calf_kneeBack"), n("calf_correctiveRoot"), {0.09f * x, 0.50f, -0.06f});
    }
    return rig;
}

// The rig with the body's bones only: twist, ik, face, corrective and end bones and the mesh node removed
an::Skeleton without_extras(const an::Skeleton& rig) {
    auto body = [](std::string_view n) {
        if (n == "Armature" || n == "root" || n == "pelvis" || n == "head" || n == "neck_01" || n == "neck_02") return true;
        if (n.starts_with("spine_0") && n.size() == 8) return true;
        if (!n.ends_with("_l") && !n.ends_with("_r")) return false;
        n.remove_suffix(2);
        for (const char* b : {"clavicle", "upperarm", "lowerarm", "hand", "thigh", "calf", "foot", "ball"}) if (n == b) return true;
        for (const char* f : {"thumb", "index", "middle", "ring", "pinky"})
            for (const char* part : {"_01", "_02", "_03", "_metacarpal"}) if (n == std::string(f) + part) return true;
        return false;
    };
    an::Skeleton out;
    std::vector<int> index(rig.size(), -1);
    for (std::size_t i = 0; i < rig.size(); ++i) {
        const int p = rig.parents[i];
        if (!body(rig.names[i]) || (p >= 0 && index[static_cast<std::size_t>(p)] < 0)) continue;
        index[i] = static_cast<int>(out.names.size());
        out.names.push_back(rig.names[i]);
        out.parents.push_back(p >= 0 ? index[static_cast<std::size_t>(p)] : -1);
        out.rest.push_back(rig.rest[i]);
    }
    return out;
}

// the rig with one more leaf bone below `parent`, halfway to `child` and `aside` of the segment's length off it
an::Skeleton with_leaf(an::Skeleton rig, std::string_view name, std::string_view parent, std::string_view child, float aside) {
    const int p = rig.find(parent), c = rig.find(child);
    if (p < 0 || c < 0) return rig;
    const an::Vec3 axis = rig.rest[static_cast<std::size_t>(c)].t;
    const an::Vec3 side = an::normalize(an::cross(axis, std::abs(axis.y) < 0.9f * an::length(axis) ? an::Vec3{0, 1, 0} : an::Vec3{1, 0, 0}));
    rig.names.emplace_back(name);
    rig.parents.push_back(p);
    rig.rest.push_back(an::Bone{an::add(an::mul(axis, 0.5f), an::mul(side, aside * an::length(axis))), {}, {1, 1, 1}});
    return rig;
}

// The signed roll of a rotation about a unit axis, in degrees
float roll_degrees(an::Quat q, an::Vec3 axis) {
    an::Quat t = an::qtwist(q, axis);
    if (t.w < 0) t = an::Quat{-t.x, -t.y, -t.z, -t.w};
    return 2.0f * std::atan2(an::dot(an::Vec3{t.x, t.y, t.z}, axis), t.w) * 57.29578f;
}

// A 3ds Max Biped body from model positions (Y up, facing +z, left +x, bones along x): clavicles under the neck, UpArmTwist and ForeTwist
// beside the upper arm and forearm, Point_Head over the face, `weapon_points` leaves on Bip01_Spine2.
an::Skeleton biped_rig(int weapon_points) {
    struct Row { const char* name; const char* parent; float x, y, z; const char* aim; };
    static const Row centre[] = {
        {"Bip01", "", 0.0f, 1.052f, 0.0f, ""}, {"Bip01_Pelvis", "Bip01", 0.0f, 1.052f, 0.0f, ""}, {"Bip01_Spine", "Bip01_Pelvis", 0.0f, 1.119f, 0.0f, ""},
        {"Bip01_Spine1", "Bip01_Spine", 0.0f, 1.202f, 0.003f, ""}, {"Bip01_Spine2", "Bip01_Spine1", 0.0f, 1.305f, 0.003f, ""},
        {"Bip01_Neck", "Bip01_Spine2", 0.0f, 1.614f, -0.001f, ""}, {"Bip01_Head", "Bip01_Neck", 0.0f, 1.682f, 0.011f, ""}, {"Point_Head", "Bip01_Head", 0.0f, 1.682f, 0.011f, ""},
        {"Point_Eye_L", "Point_Head", 0.032f, 1.792f, 0.084f, ""}, {"Bone_Eye_L", "Point_Eye_L", 0.032f, 1.792f, 0.084f, ""},
        {"Point_Eye_R", "Point_Head", -0.032f, 1.792f, 0.084f, ""}, {"Bone_Eye_R", "Point_Eye_R", -0.032f, 1.792f, 0.084f, ""},
        {"Point_Jaw", "Point_Head", 0.0f, 1.749f, 0.032f, ""}, {"Bone_Jaw", "Point_Jaw", 0.0f, 1.749f, 0.032f, ""},
    };
    static const Row weapons[] = {{"Point_HP_AR", "Bip01_Spine2", -0.116f, 1.656f, -0.173f, ""}, {"Point_HP_RailGun", "Bip01_Spine2", -0.180f, 1.658f, -0.171f, ""}};
    static const Row side[] = {
        {"Bip01_$_Thigh", "Bip01_Spine", 0.092f, 1.052f, 0.0f, ""}, {"Bip01_$_Calf", "Bip01_$_Thigh", 0.169f, 0.573f, 0.020f, ""},
        {"Bip01_$_Foot", "Bip01_$_Calf", 0.236f, 0.119f, -0.022f, ""}, {"Bip01_$_Toe0", "Bip01_$_Foot", 0.264f, 0.015f, 0.113f, ""},
        {"Bip01_$_Clavicle", "Bip01_Neck", 0.102f, 1.495f, -0.032f, "Bip01_$_UpperArm"},
        {"Bip01_$UpArmTwist", "Bip01_$_Clavicle", 0.222f, 1.495f, -0.032f, "Bip01_$_Forearm"}, {"Bip01_$UpArmTwist1", "Bip01_$UpArmTwist", 0.312f, 1.4175f, -0.0175f, ""},
        {"Bip01_$_UpperArm", "Bip01_$_Clavicle", 0.222f, 1.495f, -0.032f, "Bip01_$_Forearm"},
        {"Bip01_$_ForeTwist", "Bip01_$_UpperArm", 0.402f, 1.340f, -0.003f, "Bip01_$_Hand"}, {"Bip01_$_ForeTwist1", "Bip01_$_ForeTwist", 0.470f, 1.275f, 0.051f, ""},
        {"Bip01_$_Forearm", "Bip01_$_UpperArm", 0.402f, 1.340f, -0.003f, "Bip01_$_Hand"}, {"Bip01_$_Hand", "Bip01_$_Forearm", 0.538f, 1.210f, 0.105f, "Bip01_$_Finger2"},
        {"Bip01_$_Finger0", "Bip01_$_Hand", 0.532f, 1.178f, 0.148f, ""}, {"Bip01_$_Finger01", "Bip01_$_Finger0", 0.518f, 1.144f, 0.195f, ""},
        {"Bip01_$_Finger1", "Bip01_$_Hand", 0.591f, 1.131f, 0.198f, ""}, {"Bip01_$_Finger11", "Bip01_$_Finger1", 0.605f, 1.095f, 0.223f, ""},
        {"Bip01_$_Finger2", "Bip01_$_Hand", 0.608f, 1.118f, 0.171f, ""}, {"Bip01_$_Finger21", "Bip01_$_Finger2", 0.623f, 1.076f, 0.186f, ""},
        {"Bip01_$_Finger3", "Bip01_$_Hand", 0.616f, 1.119f, 0.129f, ""}, {"Bip01_$_Finger31", "Bip01_$_Finger3", 0.631f, 1.082f, 0.133f, ""},
        {"Point_Weapon_$Hand", "Bip01_$_Hand", 0.558f, 1.127f, 0.169f, ""},
    };
    struct Made { std::string name, parent, aim; an::Vec3 at; };
    std::vector<Made> made;
    for (const Row& r : centre) made.push_back(Made{r.name, r.parent, r.aim, an::Vec3{r.x, r.y, r.z}});
    for (int i = 0; i < weapon_points && i < 2; ++i) made.push_back(Made{weapons[i].name, weapons[i].parent, weapons[i].aim, an::Vec3{weapons[i].x, weapons[i].y, weapons[i].z}});
    auto with_side = [](std::string text, const char* letter) {
        for (std::size_t at = text.find('$'); at != std::string::npos; at = text.find('$')) text.replace(at, 1, letter);
        return text;
    };
    for (const char* letter : {"L", "R"}) for (const Row& r : side) {
        const float x = std::string_view(letter) == "L" ? r.x : -r.x;
        made.push_back(Made{with_side(r.name, letter), with_side(r.parent, letter), with_side(r.aim, letter), an::Vec3{x, r.y, r.z}});
    }
    an::Skeleton rig;
    for (const Made& m : made) { rig.names.push_back(m.name); rig.parents.push_back(rig.find(m.parent)); }
    std::vector<an::Quat> world(made.size());
    rig.rest.resize(made.size());
    for (std::size_t i = 0; i < made.size(); ++i) {
        const int p = rig.parents[i], aim = rig.find(made[i].aim);
        const an::Quat above = p >= 0 ? world[static_cast<std::size_t>(p)] : an::Quat{};
        world[i] = aim >= 0 ? an::qfrom_to(an::Vec3{1, 0, 0}, an::normalize(an::sub(made[static_cast<std::size_t>(aim)].at, made[i].at))) : above;
        const an::Vec3 offset = p >= 0 ? an::sub(made[i].at, made[static_cast<std::size_t>(p)].at) : made[i].at;
        rig.rest[i] = an::Bone{an::qrotate(an::qconj(above), offset), an::qmul(an::qconj(above), world[i]), {1, 1, 1}};
    }
    return rig;
}
}  // namespace

// A rig of the UE5 Mannequin standard maps onto the humanoid profile from the rig alone, in T- and A-pose,
// as glTF from the Bridge and as FBX (also with its end bones), without renaming a bone.
JAGE_TEST(acceptance, ue5_mannequin_rigs_map_to_the_humanoid_profile_without_renaming) {
    const auto expected = ue5_expected_map();
    for (const char* name : {"ue5-mannequin/ue5-mannequin-tpose.gltf", "ue5-mannequin/ue5-mannequin-apose.gltf", "ue5-mannequin/ue5-mannequin-tpose.fbx", "ue5-mannequin/ue5-mannequin-apose.fbx", "+ue5-mannequin/ue5-mannequin-tpose.fbx", "+ue5-mannequin/ue5-mannequin-apose.fbx"}) {
        const bool all_nodes = name[0] == '+';
        const char* file = all_nodes ? name + 1 : name;
        const an::Skeleton rig = ue5_rig(file, all_nodes);
        JAGE_CHECK(rig.size() >= 140);
        std::size_t ends = 0;
        for (const std::string& n : rig.names) ends += n.ends_with("_end") ? 1 : 0;
        JAGE_CHECK(all_nodes == (ends > 0));
        const an::Avatar a = an::auto_map(rig, *an::builtin_profile("humanoid"));
        JAGE_CHECK(a.skeleton.names == rig.names);
        JAGE_CHECK(a.map.size() == expected.size());
        int wrong = 0;
        for (const auto& [slot, bone] : expected) {
            const int got = a.bone_of(slot);
            if (got != rig.find(bone)) { ++wrong; std::printf("    %s: %s maps to %s, expected %s\n", file, slot.c_str(), got >= 0 ? rig.names[static_cast<std::size_t>(got)].c_str() : "nothing", bone.c_str()); }
        }
        JAGE_CHECK(wrong == 0);
        for (const std::string& issue : a.issues) { std::printf("    %s: %s\n", file, issue.c_str()); JAGE_CHECK(false); }
    }
}

// Twist, ik, face (jaw, eyes), corrective and end bones and a leaf beside the forearm do not disturb the mapping: the body maps
// as on the same rig without them, and the face bones take the face slots.
JAGE_TEST(acceptance, twist_ik_face_and_corrective_bones_do_not_disturb_the_ue5_mannequin_mapping) {
    for (const char* name : {"ue5-mannequin/ue5-mannequin-tpose.gltf", "ue5-mannequin/ue5-mannequin-apose.gltf", "+ue5-mannequin/ue5-mannequin-tpose.fbx", "+ue5-mannequin/ue5-mannequin-apose.fbx"}) {
        const bool all_nodes = name[0] == '+';
        const char* file = all_nodes ? name + 1 : name;
        const an::Skeleton rig = with_leaf(ue5_rig(file, all_nodes), "shield_l", "lowerarm_l", "hand_l", 0.2f);
        const an::Skeleton bare = without_extras(rig);
        JAGE_CHECK(bare.size() + 77 <= rig.size());
        const an::Avatar full = an::auto_map(rig, *an::builtin_profile("humanoid"));
        const an::Avatar body = an::auto_map(bare, *an::builtin_profile("humanoid"));
        JAGE_CHECK(body.issues.empty());
        JAGE_CHECK(body.map.size() + 3 == full.map.size());
        for (const an::SlotBinding& b : body.map) {
            const bool same = full.bone_of(b.slot) >= 0 && full.skeleton.names[static_cast<std::size_t>(full.bone_of(b.slot))] == b.bone;
            if (!same) std::printf("    %s: %s is %s without the extra bones\n", file, b.slot.c_str(), b.bone.c_str());
            JAGE_CHECK(same);
        }
        JAGE_CHECK(full.bone_of("Jaw") == rig.find("jaw") && full.bone_of("LeftEye") == rig.find("eye_l") && full.bone_of("RightEye") == rig.find("eye_r"));
        for (const an::SlotBinding& b : full.map) JAGE_CHECK(b.bone.find("twist") == std::string::npos && !b.bone.starts_with("ik_") && !b.bone.ends_with("_end"));
    }
}

// A short neck maps like a long one: necks of one, two and three bones, with and without corrective bones beside the spine and
// the limbs, give the head, the neck when there is one, both arms and both legs.
JAGE_TEST(acceptance, one_two_and_three_bone_necks_map_the_head_and_both_arms) {
    for (const bool correctives : {false, true}) for (int neck = 1; neck <= 3; ++neck) {
        const an::Skeleton rig = short_neck_rig(neck, correctives);
        const an::Avatar a = an::auto_map(rig, *an::builtin_profile("humanoid"));
        std::vector<std::pair<std::string, std::string>> want = {{"Hips", "pelvis"}, {"Spine", "spine_01"}, {"Chest", "spine_02"}, {"UpperChest", "spine_03"}, {"Head", "head"}};
        if (neck >= 2) want.emplace_back("Neck", "neck_01");
        for (const char* side : {"Left", "Right"}) {
            const std::string s = std::string(side) == "Left" ? "_l" : "_r";
            for (const auto& [slot, bone] : std::initializer_list<std::pair<const char*, const char*>>{{"Shoulder", "clavicle"}, {"UpperArm", "upperarm"}, {"LowerArm", "lowerarm"}, {"Hand", "hand"}, {"UpperLeg", "thigh"}, {"LowerLeg", "calf"}, {"Foot", "foot"}, {"Toes", "ball"}})
                want.emplace_back(side + std::string(slot), bone + s);
        }
        int wrong = 0;
        for (const auto& [slot, bone] : want) {
            const int got = a.bone_of(slot);
            if (got != rig.find(bone)) { ++wrong; std::printf("    neck of %d%s: %s maps to %s, expected %s\n", neck, correctives ? " with correctives" : "", slot.c_str(), got >= 0 ? rig.names[static_cast<std::size_t>(got)].c_str() : "nothing", bone.c_str()); }
        }
        JAGE_CHECK(wrong == 0);
        if (neck == 1) JAGE_CHECK(a.bone_of("Neck") < 0);
        for (const std::string& issue : a.issues) { std::printf("    neck of %d: %s\n", neck, issue.c_str()); JAGE_CHECK(false); }
    }
}

// A 3ds Max Biped body maps like any other: its clavicles hang from the neck and weapon points hang from the spine beside it, and none
// of that turns a weapon point into an arm or the face helper into the head, with two, one or no weapon points alike.
JAGE_TEST(acceptance, a_3ds_max_biped_body_with_clavicles_under_the_neck_maps_the_same_with_and_without_weapon_points) {
    std::vector<std::pair<std::string, std::string>> first;
    for (int points = 0; points <= 2; ++points) {
        const an::Skeleton rig = biped_rig(points);
        const an::Avatar a = an::auto_map(rig, *an::builtin_profile("humanoid"));
        std::vector<std::pair<std::string, std::string>> want = {{"Head", "Bip01_Head"}, {"UpperChest", "Bip01_Neck"}, {"Jaw", "Point_Jaw"}, {"LeftEye", "Point_Eye_L"}, {"RightEye", "Point_Eye_R"}};
        for (const char* side : {"Left", "Right"}) {
            const std::string s = std::string(side) == "Left" ? "L" : "R";
            for (const auto& [slot, bone] : std::initializer_list<std::pair<const char*, const char*>>{{"Shoulder", "Clavicle"}, {"UpperArm", "UpperArm"}, {"LowerArm", "Forearm"}, {"Hand", "Hand"}, {"UpperLeg", "Thigh"}, {"LowerLeg", "Calf"}, {"Foot", "Foot"}})
                want.emplace_back(side + std::string(slot), "Bip01_" + s + "_" + bone);
        }
        int wrong = 0;
        for (const auto& [slot, bone] : want) {
            const int got = a.bone_of(slot);
            if (got != rig.find(bone)) { ++wrong; std::printf("    %d weapon points: %s maps to %s, expected %s\n", points, slot.c_str(), got >= 0 ? rig.names[static_cast<std::size_t>(got)].c_str() : "nothing", bone.c_str()); }
        }
        JAGE_CHECK(wrong == 0);
        for (const std::string& issue : a.issues) { std::printf("    %d weapon points: %s\n", points, issue.c_str()); JAGE_CHECK(false); }
        const an::RigCheck check = an::check_rig(rig, *an::builtin_profile("humanoid"));
        if (!check.ok) std::printf("    %d weapon points: %s\n", points, check.line.c_str());
        JAGE_CHECK(check.ok);
        std::vector<std::pair<std::string, std::string>> map;
        for (const an::SlotBinding& b : a.map) map.emplace_back(b.slot, b.bone);
        if (points == 0) first = map;
        JAGE_CHECK(map == first);
    }
}

// The dungeon game's Idle and Walk retarget onto every UE5 Mannequin rig: arms down, never a T-pose, the clavicles level, and the feet
// alternate in the walk, each read from the bones by their names.
JAGE_TEST(acceptance, dungeon_idle_and_walk_retarget_onto_the_ue5_mannequin_rigs) {
    an::Skeleton source_rig;
    const std::vector<an::Clip> clips = dungeon_clips(source_rig);
    const an::Avatar source = load_avatar("adventurer.avatar.json");
    for (const char* file : kUe5Rigs) {
        const an::Avatar target = an::auto_map(ue5_rig(file), *an::builtin_profile("humanoid"));
        const an::Retarget r = an::make_retarget(source, target);
        const an::Vec3 forward = an::facing(target);
        for (const char* name : {"Idle", "Walk"}) {
            const an::Clip* clip = clip_named(clips, name);
            JAGE_CHECK(clip != nullptr);
            if (clip == nullptr) continue;
            const an::ClipBinding bind = an::bind_clip(*clip, source.skeleton);
            float lead_min = 1e9f, lead_max = -1e9f, arm_down = 1, clavicle_tilt = 0;
            bool finite = true;
            for (std::uint32_t f = 0; f < clip->frames; ++f) {
                const float t = clip->duration * static_cast<float>(f) / static_cast<float>(std::max(1u, clip->frames - 1));
                an::Pose src = source.skeleton.rest, dst, model;
                an::sample(*clip, bind, t, src);
                an::retarget(r, source.skeleton, target.skeleton, src, dst);
                target.skeleton.to_model(dst, model);
                for (const an::Bone& b : model) finite = finite && std::isfinite(b.t.x) && std::isfinite(b.t.y) && std::isfinite(b.t.z) && std::isfinite(b.r.w);
                auto at = [&](std::string_view bone) { const int b = target.skeleton.find(bone); return b >= 0 ? model[static_cast<std::size_t>(b)].t : an::Vec3{0, 1e6f, 0}; };
                const float lead = an::dot(an::sub(at("foot_l"), at("foot_r")), forward);
                lead_min = std::min(lead_min, lead);
                lead_max = std::max(lead_max, lead);
                for (const char* s : {"_l", "_r"}) {
                    const an::Vec3 arm = an::sub(at(std::string("lowerarm") + s), at(std::string("upperarm") + s));
                    arm_down = std::min(arm_down, -arm.y / std::max(1e-6f, an::length(arm)));
                    const an::Vec3 clavicle = an::sub(at(std::string("upperarm") + s), at(std::string("clavicle") + s));
                    clavicle_tilt = std::max(clavicle_tilt, std::abs(clavicle.y) / std::max(1e-6f, an::length(clavicle)));
                }
            }
            std::printf("    %s %s: arm down %.3f, clavicle tilt %.3f, foot lead %.3f to %.3f m (height %.3f)\n", file, name, static_cast<double>(arm_down), static_cast<double>(clavicle_tilt), static_cast<double>(lead_min), static_cast<double>(lead_max), static_cast<double>(target.height));
            JAGE_CHECK(finite);
            JAGE_CHECK(arm_down > 0.5f);
            JAGE_CHECK(clavicle_tilt < 0.5f);
            if (std::string_view(name) == "Walk") JAGE_CHECK(lead_min < -0.1f * target.height && lead_max > 0.1f * target.height);
        }
    }
}

// Bug: the comparison of two bodies stood every neck and spine upright, so a body whose neck leans by nature looked up in every take.
JAGE_TEST(acceptance, a_neck_and_a_spine_that_lean_by_nature_keep_the_look_of_the_take) {
    const an::Avatar from = an::auto_map(ue5_rig("ue5-mannequin/ue5-mannequin-tpose.gltf"), *an::builtin_profile("humanoid"));
    const auto slot = [](const an::Avatar& a, const char* name) { return static_cast<std::size_t>(std::max(0, a.bone_of(name))); };
    // the same body with every trunk joint moved so that the bone to it leans by `degrees`, or the whole of it lying on its back
    const auto body = [&](float degrees, bool lying) {
        an::Avatar b = from;
        an::Pose model;
        b.skeleton.to_model(b.skeleton.rest, model);
        for (const char* name : {"Chest", "Head"}) {
            const std::size_t k = slot(b, name), above = static_cast<std::size_t>(b.skeleton.parents[k]);
            const an::Vec3 line = an::sub(model[k].t, model[above].t);
            b.skeleton.rest[k].t = an::qrotate(an::qconj(model[above].r), an::qrotate(an::qaxis_angle({1, 0, 0}, degrees / 57.29578f), an::Vec3{0, an::length(line), 0}));
        }
        if (lying) { an::Bone& top = b.skeleton.rest[0]; const an::Quat back = an::qaxis_angle({1, 0, 0}, -1.5707964f); top.r = an::qmul(back, top.r); top.t = an::qrotate(back, top.t); }
        return b;
    };
    JAGE_CHECK(from.bone_of("Hips") > 0 && from.bone_of("Chest") > 0 && from.bone_of("Head") > 0);
    for (const auto& [degrees, lying] : {std::pair{0.0f, false}, std::pair{25.0f, false}, std::pair{-10.0f, false}, std::pair{0.0f, true}}) {
        const an::Avatar to = body(degrees, lying);
        const an::Retarget r = an::make_retarget(from, to);
        an::Pose was = from.skeleton.rest, out, rest_from, rest_to, is_from, is_to;
        was[slot(from, "Chest")].r = an::qmul(was[slot(from, "Chest")].r, an::qaxis_angle({0, 1, 0}, 0.2f));
        was[slot(from, "Head")].r = an::qmul(was[slot(from, "Head")].r, an::qaxis_angle({0, 0, 1}, 0.3f));
        an::retarget(r, from.skeleton, to.skeleton, was, out);
        from.skeleton.to_model(from.skeleton.rest, rest_from);
        from.skeleton.to_model(was, is_from);
        to.skeleton.to_model(body(degrees, false).skeleton.rest, rest_to);  // how the body stands, also of the lying one
        to.skeleton.to_model(out, is_to);
        float worst = 0;
        for (const char* name : {"Hips", "Spine", "Chest", "Neck", "Head"}) {
            const std::size_t f = slot(from, name), k = slot(to, name);
            const an::Quat want = an::qmul(is_from[f].r, an::qconj(rest_from[f].r)), got = an::qmul(is_to[k].r, an::qconj(rest_to[k].r));
            worst = std::max(worst, an::qangle(an::qmul(an::qconj(want), got)) * 57.29578f);
        }
        std::printf("    neck and spine lean %.0f degrees%s: a joint of the trunk turns at most %.2f degrees otherwise than in the source\n", static_cast<double>(degrees), lying ? ", stored lying" : "", static_cast<double>(worst));
        JAGE_CHECK(worst < 0.1f);
    }
}

// Bug: the comparison hung spread legs straight and left the hips where they were, so every carried foot sank into the floor.
JAGE_TEST(acceptance, a_body_that_rests_with_spread_legs_stands_on_the_ground_the_source_stands_on) {
    const an::Avatar straight = an::auto_map(ue5_rig("ue5-mannequin/ue5-mannequin-tpose.gltf"), *an::builtin_profile("humanoid"));
    const auto bone = [](const an::Avatar& a, const char* name) { return static_cast<std::size_t>(std::max(0, a.bone_of(name))); };
    const auto spread = [&](float degrees) {
        an::Avatar b = straight;
        an::Pose model;
        b.skeleton.to_model(b.skeleton.rest, model);
        for (const auto& [name, side] : {std::pair{"LeftUpperLeg", 1.0f}, std::pair{"RightUpperLeg", -1.0f}}) {
            const std::size_t k = bone(b, name), above = static_cast<std::size_t>(b.skeleton.parents[k]);
            b.skeleton.rest[k].r = an::qmul(an::qconj(model[above].r), an::qmul(an::qaxis_angle({0, 0, 1}, side * degrees / 57.29578f), model[k].r));
        }
        return b;
    };
    for (const auto& [source_degrees, target_degrees] : {std::pair{0.0f, 0.0f}, std::pair{0.0f, 12.0f}, std::pair{12.0f, 0.0f}, std::pair{6.0f, 15.0f}}) {
        const an::Avatar from = spread(source_degrees), to = spread(target_degrees);
        const an::Retarget r = an::make_retarget(from, to);
        for (const float lifted : {0.0f, 0.1f}) {
            an::Pose was = from.skeleton.rest, out, rest, is;
            an::Pose source_model;
            from.skeleton.to_model(was, source_model);
            const std::size_t hips = bone(from, "Hips"), above = static_cast<std::size_t>(from.skeleton.parents[hips]);
            was[hips].t = an::add(was[hips].t, an::qrotate(an::qconj(source_model[above].r), an::Vec3{0, lifted, 0}));
            an::retarget(r, from.skeleton, to.skeleton, was, out);
            to.skeleton.to_model(to.skeleton.rest, rest);
            to.skeleton.to_model(out, is);
            float worst = 0;
            for (const char* name : {"LeftFoot", "RightFoot"}) worst = std::max(worst, std::abs(is[bone(to, name)].t.y - rest[bone(to, name)].t.y - lifted * r.scale));
            std::printf("    legs spread by %.0f in the source and %.0f in the target, lifted by %.1f m: the feet are off by %.2f mm\n", static_cast<double>(source_degrees), static_cast<double>(target_degrees), static_cast<double>(lifted), static_cast<double>(worst) * 1000);
            JAGE_CHECK(worst < 0.0005f);
        }
    }
}

// Twist bones follow the retargeted limb: each takes its share of the next slot's roll and undoes its share of its slot bone's
// own roll, on both arms of an A-pose glTF and a T-pose FBX rig, staying on the segment.
JAGE_TEST(acceptance, twist_bones_take_their_share_of_the_retargeted_limb_roll) {
    const an::Avatar source = load_avatar("adventurer.avatar.json");
    const std::pair<const char*, float> expected_shares[] = {{"upperarm_twist_01", 0.0f}, {"upperarm_twist_02", 0.6667f}, {"lowerarm_twist_01", 0.6667f}, {"lowerarm_twist_02", 0.3333f},
                                                             {"thigh_twist_01", 0.0f}, {"thigh_twist_02", 0.6667f}, {"calf_twist_01", 0.6667f}, {"calf_twist_02", 0.3333f}};
    for (const char* file : {"ue5-mannequin/ue5-mannequin-apose.gltf", "ue5-mannequin/ue5-mannequin-tpose.fbx"}) {
        const an::Avatar target = an::auto_map(ue5_rig(file), *an::builtin_profile("humanoid"));
        const an::Skeleton& rig = target.skeleton;
        JAGE_CHECK(target.twists.size() == 16);
        for (const an::TwistBinding& t : target.twists) {
            bool known = false;
            for (const auto& [prefix, child] : expected_shares) {
                if (t.bone != std::string(prefix) + "_l" && t.bone != std::string(prefix) + "_r") continue;
                known = true;
                JAGE_CHECK(std::abs(t.child - child) < 0.01f && std::abs(t.undo - (1.0f - child)) < 0.01f && !t.locked);
            }
            JAGE_CHECK(known);
        }
        const an::Retarget r = an::make_retarget(source, target);
        JAGE_CHECK(r.twists.size() == 16);
        // the source's hands turned 80 degrees about their forearms, its upper arms 40 degrees about themselves
        an::Pose src = source.skeleton.rest, dst, model;
        for (const char* side : {".L", ".R"}) {
            const int ua = source.bone_of(std::string("upper_arm") + side), fa = source.bone_of(std::string("forearm") + side), hand = source.bone_of(std::string("hand") + side);
            JAGE_CHECK(ua >= 0 && fa >= 0 && hand >= 0);
            if (ua < 0 || fa < 0 || hand < 0) return;
            const an::Bone* rest = source.skeleton.rest.data();
            src[static_cast<std::size_t>(hand)].r = an::qmul(an::qaxis_angle(an::normalize(rest[hand].t), 80.0f / 57.29578f), rest[hand].r);
            src[static_cast<std::size_t>(ua)].r = an::qmul(an::qaxis_angle(an::qrotate(rest[ua].r, an::normalize(rest[fa].t)), 40.0f / 57.29578f), rest[ua].r);
        }
        an::retarget(r, source.skeleton, rig, src, dst);
        rig.to_model(dst, model);
        auto local_roll = [&](int bone, an::Vec3 axis) { return roll_degrees(an::qmul(dst[static_cast<std::size_t>(bone)].r, an::qconj(rig.rest[static_cast<std::size_t>(bone)].r)), axis); };
        float hand_roll[2] = {}, upper_roll[2] = {}, wrist_twist[2] = {};
        for (const an::Retarget::Twist& tw : r.twists) {
            const an::Vec3 axis = an::normalize(rig.rest[static_cast<std::size_t>(tw.child_bone)].t);
            const float child = local_roll(tw.child_bone, axis), own = local_roll(tw.slot_bone, an::qrotate(rig.rest[static_cast<std::size_t>(tw.slot_bone)].r, axis));
            const float got = local_roll(tw.bone, axis), want = tw.child * child - tw.undo * own;
            const std::string& name = rig.names[static_cast<std::size_t>(tw.bone)];
            const int side = name.ends_with("_l") ? 0 : 1;
            if (name.starts_with("lowerarm_twist_01")) { hand_roll[side] = child; wrist_twist[side] = got; }
            if (name.starts_with("upperarm_twist_01")) upper_roll[side] = own;
            if (name.find("arm") != std::string::npos) std::printf("    %s %s: %.1f degrees (next slot %.1f, own %.1f)\n", file, name.c_str(), static_cast<double>(got), static_cast<double>(child), static_cast<double>(own));
            JAGE_CHECK(std::abs(got - want) < 0.5f);
            // the twist bone stays on the line from its slot bone to the next one
            const an::Vec3 a = model[static_cast<std::size_t>(tw.slot_bone)].t, seg = an::sub(model[static_cast<std::size_t>(tw.child_bone)].t, a), off = an::sub(model[static_cast<std::size_t>(tw.bone)].t, a);
            JAGE_CHECK(an::length(an::sub(off, an::mul(seg, an::dot(off, seg) / an::dot(seg, seg)))) < 1e-4f);
        }
        for (int side = 0; side < 2; ++side) {
            JAGE_CHECK(std::abs(hand_roll[side]) > 45.0f && std::abs(upper_roll[side]) > 20.0f);
            JAGE_CHECK(std::abs(wrist_twist[side]) > 0.4f * std::abs(hand_roll[side]));
        }
    }
}

// A twist helper beside its limb bone (3ds Max Biped: UpArmTwist under the clavicle beside the upper arm, ForeTwist under the upper arm beside
// the forearm, each with a second helper below it) takes the world turn of a twist bone below the limb bone at the same place.
JAGE_TEST(acceptance, twist_helpers_beside_their_limb_bone_follow_the_retargeted_arm_like_twist_bones_below_it) {
    const an::Avatar source = load_avatar("adventurer.avatar.json");
    const an::Skeleton rig = biped_rig(0);
    const an::Avatar target = an::auto_map(rig, *an::builtin_profile("humanoid"));
    struct Want { const char* bone; const char* slot; float child; };
    const Want wanted[] = {{"Bip01_$UpArmTwist", "UpperArm", 0.0f}, {"Bip01_$UpArmTwist1", "UpperArm", 0.5f}, {"Bip01_$_ForeTwist", "LowerArm", 0.0f}, {"Bip01_$_ForeTwist1", "LowerArm", 0.5f}};
    JAGE_CHECK(target.twists.size() == 8);
    for (const char* letter : {"L", "R"}) for (const Want& w : wanted) {
        std::string bone = w.bone;
        bone.replace(bone.find('$'), 1, letter);
        const std::string slot = (std::string_view(letter) == "L" ? "Left" : "Right") + std::string(w.slot);
        bool known = false;
        for (const an::TwistBinding& t : target.twists) {
            if (t.bone != bone) continue;
            known = true;
            if (t.slot != slot || std::abs(t.child - w.child) > 0.02f || std::abs(t.undo - (1.0f - w.child)) > 0.02f) std::printf("    %s on %s child %.3f undo %.3f, expected %s child %.3f\n", bone.c_str(), t.slot.c_str(), static_cast<double>(t.child), static_cast<double>(t.undo), slot.c_str(), static_cast<double>(w.child));
            JAGE_CHECK(t.slot == slot && std::abs(t.child - w.child) < 0.02f && std::abs(t.undo - (1.0f - w.child)) < 0.02f);
        }
        JAGE_CHECK(known);
    }
    const an::Retarget r = an::make_retarget(source, target);
    JAGE_CHECK(r.twists.size() == 8);
    // the source's hands turned 80 degrees about their forearms, its upper arms 40 degrees about themselves
    an::Pose src = source.skeleton.rest, dst, model, rest_model;
    for (const char* side : {".L", ".R"}) {
        const int ua = source.bone_of(std::string("upper_arm") + side), fa = source.bone_of(std::string("forearm") + side), hand = source.bone_of(std::string("hand") + side);
        JAGE_CHECK(ua >= 0 && fa >= 0 && hand >= 0);
        if (ua < 0 || fa < 0 || hand < 0) return;
        const an::Bone* rest = source.skeleton.rest.data();
        src[static_cast<std::size_t>(hand)].r = an::qmul(an::qaxis_angle(an::normalize(rest[hand].t), 80.0f / 57.29578f), rest[hand].r);
        src[static_cast<std::size_t>(ua)].r = an::qmul(an::qaxis_angle(an::qrotate(rest[ua].r, an::normalize(rest[fa].t)), 40.0f / 57.29578f), rest[ua].r);
    }
    an::retarget(r, source.skeleton, rig, src, dst);
    rig.to_model(dst, model);
    rig.to_model(rig.rest, rest_model);
    auto local_roll = [&](int bone, an::Vec3 axis) { return roll_degrees(an::qmul(dst[static_cast<std::size_t>(bone)].r, an::qconj(rig.rest[static_cast<std::size_t>(bone)].r)), axis); };
    float largest = 0;
    for (const an::Retarget::Twist& tw : r.twists) {
        const an::Vec3 axis = an::normalize(rig.rest[static_cast<std::size_t>(tw.child_bone)].t);
        const float child = local_roll(tw.child_bone, axis), own = local_roll(tw.slot_bone, an::qrotate(rig.rest[static_cast<std::size_t>(tw.slot_bone)].r, axis));
        const float want = tw.child * child - tw.undo * own;
        largest = std::max(largest, std::abs(want));
        // in the slot bone's frame the twist bone is turned from its rest place by the roll alone
        const an::Quat now = an::qmul(an::qconj(model[static_cast<std::size_t>(tw.slot_bone)].r), model[static_cast<std::size_t>(tw.bone)].r);
        const an::Quat rest = an::qmul(an::qconj(rest_model[static_cast<std::size_t>(tw.slot_bone)].r), rest_model[static_cast<std::size_t>(tw.bone)].r);
        const an::Quat turned = an::qmul(now, an::qconj(rest));
        const std::string& name = rig.names[static_cast<std::size_t>(tw.bone)];
        std::printf("    %s: %.1f degrees about the segment, expected %.1f (next slot %.1f, own %.1f)\n", name.c_str(), static_cast<double>(roll_degrees(turned, axis)), static_cast<double>(want), static_cast<double>(child), static_cast<double>(own));
        JAGE_CHECK(std::abs(roll_degrees(turned, axis) - want) < 0.5f);
        JAGE_CHECK(an::qangle(turned) * 57.29578f < std::abs(want) + 0.5f);
        // and it stays on the line from its slot bone to the next one
        const an::Vec3 a = model[static_cast<std::size_t>(tw.slot_bone)].t, seg = an::sub(model[static_cast<std::size_t>(tw.child_bone)].t, a), off = an::sub(model[static_cast<std::size_t>(tw.bone)].t, a);
        JAGE_CHECK(an::length(an::sub(off, an::mul(seg, an::dot(off, seg) / an::dot(seg, seg)))) < 1e-4f);
    }
    JAGE_CHECK(largest > 30.0f);
}

// The twist entries are avatar data: they survive the document, a re-map keeps a locked entry and recomputes an unlocked one.
JAGE_TEST(acceptance, twist_entries_round_trip_and_a_re_map_keeps_the_locked_ones) {
    const an::Skeleton rig = ue5_rig("ue5-mannequin/ue5-mannequin-apose.gltf");
    an::Avatar a = an::auto_map(rig, *an::builtin_profile("humanoid"));
    JAGE_CHECK(a.twists.size() == 16);
    if (a.twists.size() < 2) return;
    a.twists[0].child = 0.9f;
    a.twists[0].locked = true;
    a.twists[1].child = 0.1f;
    an::Avatar read;
    std::string error;
    JAGE_CHECK(an::avatar_from_json(an::avatar_to_json(a), read, error));
    JAGE_CHECK(read.twists.size() == a.twists.size());
    for (std::size_t i = 0; i < read.twists.size() && i < a.twists.size(); ++i)
        JAGE_CHECK(read.twists[i].bone == a.twists[i].bone && read.twists[i].slot == a.twists[i].slot && read.twists[i].child == a.twists[i].child && read.twists[i].undo == a.twists[i].undo && read.twists[i].locked == a.twists[i].locked);
    const an::Avatar again = an::auto_map(rig, *an::builtin_profile("humanoid"), &read);
    JAGE_CHECK(again.twists.size() == 16);
    for (const an::TwistBinding& t : again.twists) {
        if (t.bone == a.twists[0].bone) JAGE_CHECK(t.locked && t.child == 0.9f);
        if (t.bone == a.twists[1].bone) JAGE_CHECK(!t.locked && std::abs(t.child - 0.1f) > 0.1f);
    }
}

// A hand turning past half a turn bakes a twist bone that turns on: no jump of the twist bones where the roll wraps.
JAGE_TEST(acceptance, a_baked_twist_bone_turns_on_across_the_half_turn) {
    const an::Avatar source = load_avatar("adventurer.avatar.json");
    const an::Avatar target = an::auto_map(ue5_rig("ue5-mannequin/ue5-mannequin-apose.gltf"), *an::builtin_profile("humanoid"));
    const int fa = source.bone_of("forearm.L"), hand = source.bone_of("hand.L");
    JAGE_CHECK(fa >= 0 && hand >= 0);
    if (fa < 0 || hand < 0) return;
    // the source's left hand turned from 150 to 210 degrees about its forearm over one second
    an::ClipSource turn;
    turn.name = "Turn";
    turn.duration = 1;
    turn.sample_rate = 24;
    an::BoneCurves bc;
    bc.bone = source.skeleton.names[static_cast<std::size_t>(hand)];
    bc.has_r = true;
    const an::Bone rest = source.skeleton.rest[static_cast<std::size_t>(hand)];
    an::Quat previous{};
    for (int f = 0; f <= 24; ++f) {
        an::Quat q = an::qmul(an::qaxis_angle(an::normalize(rest.t), (150.0f + 2.5f * static_cast<float>(f)) / 57.29578f), rest.r);
        if (f > 0 && an::qdot(previous, q) < 0) q = an::Quat{-q.x, -q.y, -q.z, -q.w};
        previous = q;
        const float v[4] = {q.x, q.y, q.z, q.w};
        for (int c = 0; c < 4; ++c) bc.r[c].keys.push_back(an::CurveKey{static_cast<float>(f) / 24.0f, v[c], 0, 0, false});
    }
    turn.bones.push_back(bc);
    an::Compression exact;
    exact.position_error = 1e-7f;
    const an::Clip clip = an::compress(turn, exact, &source.skeleton);
    const an::ClipSource baked = an::bake_retargeted(clip, source, target);
    float worst = 0, hand_worst = 0;
    for (const an::BoneCurves& b : baked.bones) {
        if (b.bone != "lowerarm_twist_01_l" && b.bone != "hand_l") continue;
        for (std::size_t k = 1; k < b.r[0].keys.size(); ++k) {
            const an::Quat p{b.r[0].keys[k - 1].value, b.r[1].keys[k - 1].value, b.r[2].keys[k - 1].value, b.r[3].keys[k - 1].value};
            const an::Quat q{b.r[0].keys[k].value, b.r[1].keys[k].value, b.r[2].keys[k].value, b.r[3].keys[k].value};
            const float step = an::qangle(an::qmul(an::qconj(p), q)) * 57.29578f;
            (b.bone == "hand_l" ? hand_worst : worst) = std::max(b.bone == "hand_l" ? hand_worst : worst, step);
        }
    }
    std::printf("    largest step between baked frames: lowerarm_twist_01_l %.2f, hand_l %.2f degrees\n", static_cast<double>(worst), static_cast<double>(hand_worst));
    JAGE_CHECK(hand_worst > 1.0f && hand_worst < 5.0f);
    JAGE_CHECK(worst > 0.5f && worst < 5.0f);
}

// An outfit switch mid-walk keeps the phase.
JAGE_TEST(acceptance, outfit_switch_mid_walk_keeps_the_phase) {
    jage::renderer::link_renderer_components();
    const Library lib = register_adventurer();
    an::PartCatalog catalog;
    catalog.name = "wardrobe";
    catalog.parts.push_back(an::Part{"tunic", "torso", {"torso", "arms"}, {}, {{"00000000000000a1", ""}}});
    catalog.parts.push_back(an::Part{"coat", "torso", {"torso", "arms"}, {"arms"}, {{"00000000000000a2", ""}, {"00000000000000a3", ""}}});
    catalog.parts.push_back(an::Part{"boots", "feet", {"feet"}, {}, {{"00000000000000a4", ""}}});
    an::register_catalog(0x6a20, catalog);
    ecs::World switched, plain;
    ecs::Entity a = character(switched, lib, {0, 0, 0}), b = character(plain, lib, {0, 0, 0});
    for (ecs::World* w : {&switched, &plain}) {
        const ecs::Entity e = w == &switched ? a : b;
        (void)w->add(e, ecs::type_id<an::Appearance>());
        an::Appearance* app = w->get<an::Appearance>(e);
        app->catalog.id = 0x6a20;
        app->parts.push_back(jage::schema::intern("tunic"));
        app->parts.push_back(jage::schema::intern("boots"));
    }
    const float dt = 1.0f / 60.0f;
    auto step = [&](ecs::World& w, ecs::Entity e) {
        if (an::AnimatorState* s = w.get<an::AnimatorState>(e); s != nullptr && !s->parameters.empty()) s->parameters[0] = 1;  // walk
        an::tick_world(w, static_cast<double>(dt));
        an::present_world(w, 1, dt);
    };
    for (int k = 0; k < 40; ++k) { step(switched, a); step(plain, b); }
    // mid-walk: the tunic becomes a coat
    an::Appearance* app = switched.get<an::Appearance>(a);
    app->parts.clear();
    app->parts.push_back(jage::schema::intern("coat"));
    app->parts.push_back(jage::schema::intern("boots"));
    ++app->revision;
    bool same = true;
    for (int k = 0; k < 40; ++k) {
        step(switched, a);
        step(plain, b);
        const an::AnimatorState* sa = switched.get_read<an::AnimatorState>(a);
        const an::AnimatorState* sb = plain.get_read<an::AnimatorState>(b);
        same = same && sa->layers.size() == 1 && sb->layers.size() == 1 && sa->layers[0].state == sb->layers[0].state && sa->layers[0].time == sb->layers[0].time && sa->layers[0].next == sb->layers[0].next;
    }
    JAGE_CHECK(same);
    JAGE_CHECK(switched.get_read<an::AnimatorState>(a)->layers[0].state == 1);  // still walking
    // the part entities follow the switch: the coat's two meshes, the boots, no tunic
    std::vector<std::string> parts;
    for (const jage::schema::EntityRef c : ecs::children_of(switched, a)) if (const auto* n = switched.get_read<sc::EntityName>(ecs::Entity::from_id(c.id))) parts.emplace_back(jage::schema::intern_text(n->name));
    std::sort(parts.begin(), parts.end());
    JAGE_CHECK((parts == std::vector<std::string>{"part:boots/0", "part:coat/0", "part:coat/1"}));
}

// A constraint places from the pose of this frame: its source rides the walking character's bone, the renderer sees both together.
JAGE_TEST(constraints, a_constraint_follows_its_sources_presented_pose_after_the_animation_and_before_rendering) {
    const Library lib = register_adventurer();
    ecs::World w;
    const ecs::Entity a = character(w, lib, {0, 0, 0});
    const ecs::Entity socket = w.create<sc::Transform, an::Attachment>();
    w.get<an::Attachment>(socket)->character.id = a.id();
    w.get<an::Attachment>(socket)->bone = jage::schema::intern(lib.avatar.skeleton.names[1]);
    const ecs::Entity follower = w.create<sc::Transform, an::TransformConstraint>();
    an::TransformConstraint* c = w.get<an::TransformConstraint>(follower);
    c->kind = an::ConstraintKind::Position;
    an::ConstraintSource src;
    src.entity.id = socket.id();
    c->sources.push_back(src);
    c->position_offset = {0, 0.5f, 0};
    const float dt = 1.0f / 60.0f;
    float travelled = 0;
    an::Vec3 before{};
    for (int k = 0; k < 30; ++k) {
        if (an::AnimatorState* st = w.get<an::AnimatorState>(a); st != nullptr && !st->parameters.empty()) st->parameters[0] = 1;
        an::tick_world(w, static_cast<double>(dt));
        an::present_world(w, 1, dt);
        const an::Presented p = an::presented(w);
        JAGE_CHECK(p.worlds != nullptr && p.worlds->contains(socket.id()) && p.worlds->contains(follower.id()));
        if (p.worlds == nullptr || !p.worlds->contains(socket.id()) || !p.worlds->contains(follower.id())) return;
        const an::Vec3 bone{p.worlds->at(socket.id()).m[12], p.worlds->at(socket.id()).m[13], p.worlds->at(socket.id()).m[14]};
        const an::Vec3 got{p.worlds->at(follower.id()).m[12], p.worlds->at(follower.id()).m[13], p.worlds->at(follower.id()).m[14]};
        JAGE_CHECK(std::abs(got.x - bone.x) < 1e-5f && std::abs(got.y - bone.y - 0.5f) < 1e-5f && std::abs(got.z - bone.z) < 1e-5f);
        if (k > 0) travelled += an::length(an::sub(bone, before));
        before = bone;
    }
    JAGE_CHECK(travelled > 0.01f);  // the bone moved, so the follower read each frame's pose
    std::printf("    the socket travelled %.4f m in 30 frames, the follower with it\n", static_cast<double>(travelled));
}

// Bug: the tick dressed a disabled character and the presentation placed the entity of a disabled attachment.
JAGE_TEST(acceptance, a_disabled_character_is_not_dressed_and_a_disabled_attachment_is_not_placed) {
    jage::renderer::link_renderer_components();
    const Library lib = register_adventurer();
    an::PartCatalog catalog;
    catalog.name = "wardrobe";
    catalog.parts.push_back(an::Part{"tunic", "torso", {"torso", "arms"}, {}, {{"00000000000000a1", ""}}});
    an::register_catalog(0x6a21, catalog);
    ecs::World w;
    const ecs::Entity a = character(w, lib, {0, 0, 0});
    (void)w.add(a, ecs::type_id<an::Appearance>());
    w.get<an::Appearance>(a)->catalog.id = 0x6a21;
    w.get<an::Appearance>(a)->parts.push_back(jage::schema::intern("tunic"));
    const ecs::Entity socket = w.create<sc::Transform, an::Attachment>();
    w.get<an::Attachment>(socket)->character.id = a.id();
    w.get<an::Attachment>(socket)->bone = jage::schema::intern(lib.avatar.skeleton.names[1]);
    const float dt = 1.0f / 60.0f;
    auto frame = [&] {
        an::tick_world(w, static_cast<double>(dt));
        an::present_world(w, 1, dt);
        const an::Presented p = an::presented(w);
        return p.worlds != nullptr && p.worlds->contains(socket.id());
    };
    w.set_enabled(a, false);
    w.set_enabled(socket, false);
    JAGE_CHECK(!frame() && ecs::children_of(w, a).empty());
    w.set_enabled(a, true);
    JAGE_CHECK(!frame() && !ecs::children_of(w, a).empty());
    w.set_enabled(socket, true);
    JAGE_CHECK(frame());
}

// Bug: a character whose chunk or scene went left its part entities behind, at the world's origin.
JAGE_TEST(acceptance, the_parts_of_a_dressed_character_go_with_it) {
    jage::renderer::link_renderer_components();
    const Library lib = register_adventurer();
    an::PartCatalog catalog;
    catalog.name = "wardrobe";
    catalog.parts.push_back(an::Part{"tunic", "torso", {"torso", "arms"}, {}, {{"00000000000000a1", ""}, {"00000000000000a2", ""}}});
    an::register_catalog(0x6a22, catalog);
    ecs::World w;
    const std::size_t before = w.entity_count();
    const ecs::Entity a = character(w, lib, {0, 0, 0}), stays = character(w, lib, {2, 0, 0});
    for (const ecs::Entity e : {a, stays}) {
        (void)w.add(e, ecs::type_id<an::Appearance>());
        w.get<an::Appearance>(e)->catalog.id = 0x6a22;
        w.get<an::Appearance>(e)->parts.push_back(jage::schema::intern("tunic"));
    }
    w.set(a, sc::SceneOwner{7});
    an::tick_world(w, 1.0 / 60);
    const std::size_t dressed = w.entity_count() - before;
    std::vector<ecs::Entity> gone{a};
    (void)sc::destroy_owned(w, 7, gone, 64);
    an::tick_world(w, 1.0 / 60);
    std::printf("    %zu entities with two dressed characters, %zu after the scene of one is gone\n", dressed, w.entity_count() - before);
    JAGE_CHECK(dressed == 6 && w.entity_count() - before == 3 && ecs::children_of(w, stays).size() == 2);
}

// Bug: each correction of a networked client ran the ticks since then again for every character of its world, so one the server does not
// know, of the client's own scene or chunk, ran ahead of its clock.
JAGE_TEST(acceptance, a_replayed_tick_advances_only_the_characters_the_client_predicts) {
    const Library lib = register_adventurer();
    ecs::World w;
    const ecs::Entity own = character(w, lib, {0, 0, 0}), ghost = w.create<sc::Transform, sc::LocalToWorld>(), predicted = character(w, lib, {1, 0, 0});
    ecs::set_parent(w, predicted, ghost);
    (void)w.add(ghost, ecs::type_id<jage::replication::Simulated>());
    const ecs::Entity crowd = w.create<an::CrowdMember, sc::Transform>();
    w.get<an::CrowdMember>(crowd)->clip.id = lib.clip_ids[1];
    w.get<an::CrowdMember>(crowd)->speed = 1;
    jage::sim::Simulation sim(w, 60);
    (void)sim.run(10);
    const auto ticks = [&](ecs::Entity e) { const auto* s = w.get_read<an::AnimatorState>(e); return s != nullptr ? s->tick : 0u; };
    const std::uint32_t own_before = ticks(own), predicted_before = ticks(predicted);
    const std::uint64_t phase = w.get_read<an::CrowdMember>(crowd)->phase;
    for (std::uint64_t k = sim.step() - 4; k < sim.step(); ++k) sim.predict(k);
    std::printf("    four ticks again: the client's own character %u, the predicted one %u\n", ticks(own) - own_before, ticks(predicted) - predicted_before);
    JAGE_CHECK(own_before == 10 && ticks(own) == own_before && ticks(predicted) == predicted_before + 4 && phase != 0 && w.get_read<an::CrowdMember>(crowd)->phase == phase);
}

// A skirt with spring bones follows a turn without interpenetrating the legs in the test walk.
JAGE_TEST(acceptance, skirt_springs_follow_a_turn_without_entering_the_legs) {
    an::Skeleton rig;
    const std::vector<an::Clip> clips = dungeon_clips(rig);
    const an::Avatar avatar = load_avatar("adventurer.avatar.json");
    an::Skeleton s = avatar.skeleton;
    const int pelvis = s.find("pelvis");
    JAGE_CHECK(pelvis >= 0 && clip_named(clips, "Walk") != nullptr);
    if (pelvis < 0 || clip_named(clips, "Walk") == nullptr) return;
    // four panels of three bones hanging from the pelvis around the legs, as long garments are rigged
    std::vector<int> roots;
    for (int panel = 0; panel < 4; ++panel) {
        const float ang = 1.5707964f * static_cast<float>(panel);
        int parent = pelvis;
        for (int k = 0; k < 3; ++k) {
            s.names.push_back("skirt_" + std::to_string(panel) + "_" + std::to_string(k));
            s.parents.push_back(parent);
            const an::Vec3 t = k == 0 ? an::Vec3{0.17f * std::sin(ang), -0.05f, 0.17f * std::cos(ang)} : an::Vec3{0.02f * std::sin(ang), -0.14f, 0.02f * std::cos(ang)};
            s.rest.push_back(an::Bone{t, {}, {1, 1, 1}});
            parent = static_cast<int>(s.size() - 1);
            if (k == 0) roots.push_back(parent);
        }
    }
    const an::Clip& walk = *clip_named(clips, "Walk");
    const an::ClipBinding bind = an::bind_clip(walk, s);
    std::vector<an::SpringState> chains(roots.size());
    for (std::size_t i = 0; i < roots.size(); ++i) an::spring_chain_bones(s, roots[i], chains[i].bones);
    const an::SpringParams params{0.35f, 0.15f, 2.0f, 0.05f, 0.03f, 1.2f};
    float worst = 1e9f;
    const float dt = 1.0f / 60.0f;
    for (int f = 0; f < 240; ++f) {
        const float t = static_cast<float>(f) * dt;
        an::PoseSpace ps{&s, s.rest, {}};
        an::sample(walk, bind, std::fmod(t, walk.duration), ps.local);
        ps.build();
        // the test walk turns a quarter circle in its first second and walks on
        const an::Bone to_world{{0, 0, 0.8f * t}, an::qaxis_angle({0, 1, 0}, 1.5707964f * std::min(t, 1.0f)), {1, 1, 1}};
        std::vector<an::SpringCapsule> legs;
        for (const auto& [a, b] : {std::pair{"thigh.L", "shin.L"}, std::pair{"shin.L", "foot.L"}, std::pair{"thigh.R", "shin.R"}, std::pair{"shin.R", "foot.R"}})
            legs.push_back(an::SpringCapsule{ps.model[static_cast<std::size_t>(s.find(a))].t, ps.model[static_cast<std::size_t>(s.find(b))].t, 0.06f});
        for (an::SpringState& c : chains) an::spring_step(ps, c, params, legs, to_world, dt);
        // every simulated skirt bone stays outside the leg capsules (a panel's first bone rides on the pelvis)
        for (const an::SpringState& c : chains) for (std::size_t i = 1; i < c.bones.size(); ++i) {
            const an::Vec3 p = ps.model[static_cast<std::size_t>(c.bones[i])].t;
            for (const an::SpringCapsule& cap : legs) {
                const an::Vec3 ab = an::sub(cap.b, cap.a);
                const float u = std::clamp(an::dot(an::sub(p, cap.a), ab) / std::max(1e-8f, an::dot(ab, ab)), 0.0f, 1.0f);
                worst = std::min(worst, an::length(an::sub(p, an::add(cap.a, an::mul(ab, u)))) - cap.radius);
            }
        }
    }
    std::printf("    closest skirt bone to a leg: %.4f m beyond the capsule\n", static_cast<double>(worst));
    JAGE_CHECK(worst > -0.002f);
}

// 200 fully evaluated characters plus 2 000 crowd characters hold the profile's frame rate on the desktop target.
JAGE_TEST(acceptance, two_hundred_full_and_two_thousand_crowd_characters_hold_the_frame_rate) {
    const Library lib = register_adventurer();
    an::register_skin(0x6a30, lib.avatar.skeleton.names);
    ecs::World w;
    std::vector<ecs::Entity> full, crowd;
    for (int i = 0; i < 200; ++i) {
        const ecs::Entity e = character(w, lib, {static_cast<float>(i % 20), 0, static_cast<float>(i / 20)});
        (void)w.add(e, ecs::type_id<an::FootPlacement>());
        (void)w.add(e, ecs::type_id<an::LookAt>());
        w.get<an::LookAt>(e)->position = {0, 1.5f, 30};
        full.push_back(e);
    }
    for (int i = 0; i < 2000; ++i) {
        const ecs::Entity e = w.create<an::CrowdMember, sc::Transform>();
        an::CrowdMember* m = w.get<an::CrowdMember>(e);
        m->clip.id = lib.clip_ids[1 + i % 2];
        m->avatar.id = lib.avatar_id;
        m->phase = an::loop_fraction(static_cast<double>((i * 37) % 100) / 100.0);
        crowd.push_back(e);
    }
    // a miss runs the whole frame loop again
    const auto run = [&] {
        jobs::start(0);
        std::vector<sc::Mat4> palette(lib.avatar.skeleton.size());
        const float dt = 1.0f / 60.0f;
        // a fixed calibration job on the same pool after each frame meets the same contention: a shared runner's load stalls both alike
        std::vector<std::uint64_t> sink(256);
        auto calibrate = [&] {
            jobs::Counter done;
            jobs::parallel_for(jobs::ParallelForDesc{"anim-calibration", "animation", sink.size(), 1, [&](std::size_t b, std::size_t e) {
                for (std::size_t i = b; i < e; ++i) {
                    std::uint64_t x = i + 1;
                    for (int k = 0; k < 20000; ++k) x = x * 6364136223846793005ull + 1442695040888963407ull;
                    sink[i] = x;
                }
            }, &done});
            jobs::wait(done);
        };
        double worst = 0, total = 0;
        std::vector<double> frames, ratios;
        std::uint32_t posed_min = 1u << 30, crowd_poses_max = 0;
        for (int f = 0; f < 120; ++f) {
            for (const ecs::Entity e : full) if (an::AnimatorState* s = w.get<an::AnimatorState>(e); s != nullptr && !s->parameters.empty()) s->parameters[0] = (f / 30 + static_cast<int>(e.index)) % 2 == 0 ? 1.0f : 0.0f;
            const auto t0 = std::chrono::steady_clock::now();
            an::tick_world(w, static_cast<double>(dt));
            an::present_world(w, 0.5f, dt);
            // what the renderer asks per frame: every full character's palette, every crowd member's group key and pose
            for (const ecs::Entity e : full) (void)an::model_bones(w, e, 0x6a30, palette);
            // the crowd's groups from the presented keys, one pose per group as the renderer skins them
            const an::Presented shown = an::presented(w);
            std::unordered_set<std::uint64_t> groups;
            for (const ecs::Entity e : crowd) if (const auto it = shown.shares->find(e.id()); it != shown.shares->end() && groups.insert(it->second).second) (void)an::model_bones(w, e, 0x6a30, palette);
            const auto t1 = std::chrono::steady_clock::now();
            calibrate();
            const auto t2 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count(), cal = std::chrono::duration<double, std::milli>(t2 - t1).count();
            if (f >= 10) { worst = std::max(worst, ms); total += ms; frames.push_back(ms); ratios.push_back(ms / cal); }
            const an::Stats st = an::stats();
            posed_min = std::min(posed_min, st.evaluated);
            crowd_poses_max = std::max(crowd_poses_max, st.crowd_poses);
        }
        jobs::stop();
        const auto median = [](std::vector<double> v) { std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end()); return v[v.size() / 2]; };
        const double frame_median = median(frames), ratio_median = median(ratios);
        std::printf("    200 full + 2000 crowd: %.3f ms median, %.3f ms mean, %.3f ms worst per frame (animation CPU), %.2f calibration jobs, %u crowd poses per frame\n", frame_median,
                    total / 110.0, worst, ratio_median, crowd_poses_max);
        JAGE_CHECK(posed_min == 200);              // every full character posed every frame
        JAGE_CHECK(crowd_poses_max <= 64);         // the crowd shares a pose per clip and phase bucket (30 a second of a 1 s clip)
        return ratio_median;
    };
#if defined(__OPTIMIZE__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#if !(defined(__has_feature) && (__has_feature(address_sanitizer) || __has_feature(thread_sanitizer)))
    constexpr double kCalibrationJobs = 5.5;  // a quarter of the 60 Hz frame on the idle Linux bench host, in calibration jobs
    jage::test::timing_bound("animation.acceptance 200 full and 2000 crowd characters", jage::test::Bound::Below, kCalibrationJobs, "calibration jobs (the median frame)", run);
#else
    (void)run();
#endif
#else
    (void)run();
#endif
}

// A predicted lunge lands at the same position on client and server across 1 000 rollbacks.
JAGE_TEST(acceptance, predicted_lunge_lands_identically_on_client_and_server_across_rollbacks) {
    an::reset_system();
    // a lunge: the root travels 1.5 m forward over 0.5 s with a sway, root motion on
    an::Skeleton rig;
    rig.names = {"root", "hips"};
    rig.parents = {-1, 0};
    rig.rest = {an::Bone{}, an::Bone{{0, 1, 0}, {}, {1, 1, 1}}};
    an::ClipSource src;
    src.name = "Lunge";
    src.duration = 0.5f;
    src.sample_rate = 60;
    src.root_bone = "root";
    src.settings.loop = true;
    an::BoneCurves root;
    root.bone = "root";
    root.has_t = true;
    for (int k = 0; k <= 30; ++k) {
        const float t = static_cast<float>(k) / 60.0f, u = t / 0.5f;
        const float v[3] = {0.1f * std::sin(6.2831853f * u), 0, 1.5f * u * u * (3 - 2 * u)};
        for (int c = 0; c < 3; ++c) root.t[c].keys.push_back(an::CurveKey{t, v[c], 0, 0, false});
    }
    src.bones.push_back(root);
    an::register_clip(0x6b00, an::compress(src, an::Compression{}, &rig));
    an::Avatar av;
    av.skeleton = rig;
    an::register_avatar(0x6b01, av);
    const std::uint64_t ids[] = {0x6b00};
    const char* names[] = {"Lunge"};
    an::register_graph(0x6b02, locomotion_graph(ids, names));
    auto make = [&](ecs::World& w) {
        const ecs::Entity e = w.create<an::Animator, sc::Transform>();
        an::Animator* a = w.get<an::Animator>(e);
        a->graph.id = 0x6b02;
        a->avatar.id = 0x6b01;
        a->apply_root_motion = true;
        w.get<sc::Transform>(e)->rotation = an::qaxis_angle({0, 1, 0}, 0.3f);
        return e;
    };
    const float dt = 1.0f / 60.0f;
    ecs::World server, client;
    const ecs::Entity se = make(server), ce = make(client);
    for (int k = 0; k < 1030; ++k) an::tick_world(server, static_cast<double>(dt));
    // the client predicts, and every tick rolls back three ticks to the last confirmed state and predicts them again
    struct Saved { an::AnimatorState state; sc::Transform transform; an::RootMotion root; };
    std::vector<Saved> history;
    std::uint32_t rollbacks = 0;
    for (int k = 0; k < 1030; ++k) {
        an::tick_world(client, static_cast<double>(dt));
        history.push_back(Saved{*client.get<an::AnimatorState>(ce), *client.get<sc::Transform>(ce), *client.get<an::RootMotion>(ce)});
        if (k >= 30 && rollbacks < 1000) {
            const Saved& confirmed = history[static_cast<std::size_t>(k - 3)];
            *client.get<an::AnimatorState>(ce) = confirmed.state;
            *client.get<sc::Transform>(ce) = confirmed.transform;
            *client.get<an::RootMotion>(ce) = confirmed.root;
            for (int r = 0; r < 3; ++r) an::tick_world(client, static_cast<double>(dt));
            ++rollbacks;
        }
    }
    const sc::Transform* a = server.get_read<sc::Transform>(se);
    const sc::Transform* b = client.get_read<sc::Transform>(ce);
    JAGE_CHECK(rollbacks == 1000);
    JAGE_CHECK(std::memcmp(&a->position, &b->position, sizeof a->position) == 0 && std::memcmp(&a->rotation, &b->rotation, sizeof a->rotation) == 0);
    // the lunges travelled: 1030 ticks loop the half-second clip 34 times
    JAGE_CHECK(an::length(a->position) > 30);
}

// Bug: a part of the root's movement that a take keeps in the pose moved the figure as well: twice as high, twice as far, turned twice.
JAGE_TEST(acceptance, a_root_kept_in_the_pose_moves_the_drawn_body_once) {
    constexpr float kHigh = 0.3f, kAhead = 0.8f, kDegrees = 57.29578f;
    an::Skeleton rig;
    rig.names = {"root", "hips"};
    rig.parents = {-1, 0};
    rig.rest = {an::Bone{}, an::Bone{{0, 1, 0}, {}, {1, 1, 1}}};
    an::Avatar av;
    av.skeleton = rig;
    const auto drawn = [&](an::ClipSettings keeps, float turn) {
        an::reset_system();
        an::ClipSource src;
        src.name = "Hop";
        src.duration = 0.5f;
        src.sample_rate = 60;
        src.root_bone = "root";
        src.settings = keeps;
        an::BoneCurves root;
        root.bone = "root";
        root.has_t = root.has_r = true;
        for (int k = 0; k <= 30; ++k) {
            const float t = static_cast<float>(k) / 60.0f, v[3] = {0, kHigh * t / 0.5f, kAhead * t / 0.5f};
            const an::Quat q = an::qaxis_angle({0, 1, 0}, turn * t / 0.5f / kDegrees);
            const float r[4] = {q.x, q.y, q.z, q.w};
            for (std::size_t c = 0; c < 3; ++c) root.t[c].keys.push_back(an::CurveKey{t, v[c], 0, 0, false});
            for (std::size_t c = 0; c < 4; ++c) root.r[c].keys.push_back(an::CurveKey{t, r[c], 0, 0, false});
        }
        src.bones.push_back(root);
        const an::Clip take = an::compress(src, an::Compression{}, &rig);
        an::Pose own = rig.rest;
        an::sample(take, an::bind_clip(take, rig), 0.25f, own);
        an::register_clip(0x6b10, take);
        an::register_avatar(0x6b11, av);
        const std::uint64_t ids[] = {0x6b10};
        const char* names[] = {"Hop"};
        an::register_graph(0x6b12, locomotion_graph(ids, names));
        ecs::World w;
        const ecs::Entity e = w.create<an::Animator, sc::Transform>();
        an::Animator* a = w.get<an::Animator>(e);
        a->graph.id = 0x6b12;
        a->avatar.id = 0x6b11;
        a->apply_root_motion = true;
        for (int k = 0; k < 15; ++k) an::tick_world(w, 1.0 / 60);
        an::present_world(w, 1.0f, 1.0f / 60);
        const an::Pose model = an::last_pose(w, e);
        JAGE_CHECK(model.size() == 2);
        const sc::Transform* at = w.get_read<sc::Transform>(e);
        return std::pair{an::compose(an::Bone{{at->position.x, at->position.y, at->position.z}, at->rotation, {1, 1, 1}}, model[0]), own[0]};
    };
    for (const float turn : {0.0f, 90.0f}) for (const bool height : {false, true}) for (const bool ground : {false, true}) for (const bool rotation : {false, true}) {
        if (rotation && turn == 0) continue;
        an::ClipSettings keeps;
        keeps.bake_height = height, keeps.bake_xz = ground, keeps.bake_rotation = rotation;
        const auto [at, take] = drawn(keeps, turn);
        const float turned = 2 * std::atan2(at.r.y, at.r.w) * kDegrees, asked = 2 * std::atan2(take.r.y, take.r.w) * kDegrees;
        const auto in = [](bool pose) { return pose ? "pose" : "figure"; };
        std::printf("    height in the %s, way in the %s, turn in the %s: the drawn root lies %.3f m aside, %.3f m up, %.3f m ahead and has turned %.2f degrees, the take 0, %.3f, %.3f and %.2f\n", in(height), in(ground), in(rotation),
                    static_cast<double>(at.t.x), static_cast<double>(at.t.y), static_cast<double>(at.t.z), static_cast<double>(turned), static_cast<double>(take.t.y), static_cast<double>(take.t.z), static_cast<double>(asked));
        JAGE_CHECK(std::abs(take.t.y - kHigh / 2) < 0.005f && std::abs(take.t.z - kAhead / 2) < 0.005f && std::abs(asked - turn / 2) < 0.5f);
        JAGE_CHECK(an::length(an::sub(at.t, take.t)) < 0.005f && std::abs(turned - asked) < 0.05f);
    }
}

// The tick hash of a scene with 300 animated NPCs is identical across runs (and the pose across thread counts).
JAGE_TEST(acceptance, tick_hash_of_three_hundred_animated_npcs_is_identical_across_runs) {
    auto run = [](unsigned workers, std::uint64_t& hash, std::vector<an::Pose>& poses) {
        const Library lib = register_adventurer();
        if (workers > 0) jobs::start(workers);
        ecs::World w;
        std::vector<ecs::Entity> npcs;
        for (int i = 0; i < 300; ++i) npcs.push_back(character(w, lib, {static_cast<float>(i % 17), 0, static_cast<float>(i / 17)}));
        const float dt = 1.0f / 30.0f;
        for (int k = 0; k < 600; ++k) {
            for (std::size_t i = 0; i < npcs.size(); ++i) {
                an::AnimatorState* s = w.get<an::AnimatorState>(npcs[i]);
                if (s == nullptr || s->parameters.size() < 2) continue;
                s->parameters[0] = ((k / 45 + static_cast<int>(i)) % 3) == 0 ? 1.0f : 0.0f;
                if ((k + static_cast<int>(i) * 7) % 97 == 0) s->parameters[1] = 1;  // an attack now and then
            }
            an::tick_world(w, static_cast<double>(dt));
        }
        an::present_world(w, 0.37f, dt);
        hash = ecs::world_hash(w);
        poses.clear();
        for (const ecs::Entity e : npcs) poses.push_back(an::last_pose(w, e));
        if (workers > 0) jobs::stop();
    };
    std::uint64_t h1 = 0, h2 = 0, h3 = 0;
    std::vector<an::Pose> p1, p2, p3;
    run(4, h1, p1);
    run(4, h2, p2);
    run(0, h3, p3);
    JAGE_CHECK(h1 != 0 && h1 == h2 && h1 == h3);
    bool same = p1.size() == 300 && p1.size() == p3.size();
    for (std::size_t i = 0; same && i < p1.size(); ++i) same = p1[i].size() == p3[i].size() && !p1[i].empty() && std::memcmp(p1[i].data(), p3[i].data(), p1[i].size() * sizeof(an::Bone)) == 0;
    JAGE_CHECK(same);
}

// presenting frames between ticks leaves the world hash of a converted rig with an Appearance as it is
JAGE_TEST(system, an_unticked_actor_uses_the_graph_default_without_adding_state) {
    const auto assets = register_adventurer();
    ecs::World world;
    const auto actor = character(world, assets, {});
    an::ClipSource idle;
    idle.duration = 1;
    auto& curve = idle.bones.emplace_back();
    curve.bone = assets.avatar.skeleton.names.front();
    curve.has_t = true;
    curve.t[0].keys = {{0, 3}};
    curve.t[1].keys = {{0, 1}};
    curve.t[2].keys = {{0, 0}};
    an::register_clip(assets.clip_ids[0], an::compress(idle));
    const auto before = ecs::world_hash(world);
    const auto definition = an::definition_of(world, actor);
    const auto* walk = clip_named(assets.clips, "Walk");
    JAGE_CHECK(definition && walk);
    if (!definition || !walk) return;
    an::AnimatorState initial;
    an::reset(*definition, initial);
    an::Pose graph, expected;
    an::evaluate(*definition, initial, 0, false, graph);
    JAGE_CHECK(!graph.empty() && graph.front().t.x == 3);
    auto sample = definition->skeleton.rest;
    an::sample(*walk, an::bind_clip(*walk, definition->skeleton), 0.25f, sample);
    an::blend(expected, graph, sample, 0.5f);
    const an::PoseClip clips[]{{assets.clip_ids[1], 0.25f}};
    JAGE_CHECK(an::set_pose_override(world, actor, clips, 0.5f));
    an::present_world(world, 0, 0);
    const auto actual = an::last_pose(world, actor);
    bool equal = actual.size() == expected.size();
    for (std::size_t i = 0; equal && i < expected.size(); ++i)
        equal = an::length(an::sub(actual[i].t, expected[i].t)) < 1e-5f && std::abs(an::qdot(actual[i].r, expected[i].r)) > 0.99999f;
    JAGE_CHECK(equal && !world.has<an::AnimatorState>(actor) && ecs::world_hash(world) == before);
    an::reset_system();
}

// A script sets a parameter of an animator before its first tick, often in a loop over the new ones: the call moves no row and the tick takes the value over.
JAGE_TEST(system, a_parameter_set_before_the_first_tick_moves_no_row_and_reaches_the_state) {
    const auto assets = register_adventurer();
    ecs::World world;
    const auto actor = character(world, assets, {}), other = character(world, assets, {1, 0, 0});
    const auto definition = an::definition_of(world, actor);
    JAGE_CHECK(definition && !definition->graph.parameters.empty());
    if (!definition || definition->graph.parameters.empty()) return;
    const std::uint64_t rows = world.row_changes(), before = ecs::world_hash(world);
    an::AnimatorState* early = an::state_of(world, actor);
    JAGE_CHECK(early != nullptr && early == an::state_of(world, actor));
    if (early == nullptr) return;
    an::reset(*definition, *early);
    JAGE_CHECK(an::set_parameter(*definition, *early, 0, 1));
    JAGE_CHECK(!world.has<an::AnimatorState>(actor) && world.row_changes() == rows && ecs::world_hash(world) == before);
    an::tick_world(world, 1.0 / 60.0);
    const auto *moved = world.get_read<an::AnimatorState>(actor), *rest = world.get_read<an::AnimatorState>(other);
    JAGE_CHECK(moved != nullptr && rest != nullptr && !moved->parameters.empty() && !rest->parameters.empty());
    if (moved == nullptr || rest == nullptr || moved->parameters.empty() || rest->parameters.empty()) return;
    JAGE_CHECK(moved->parameters[0] == 1 && rest->parameters[0] == 0);
    JAGE_CHECK(an::state_of(world, actor) == world.get<an::AnimatorState>(actor));
    an::reset_system();
}

// A host answers the resolver under its own lock and calls the library under it too, so no path names an entity under the library's
JAGE_TEST(system, every_path_names_entities_outside_the_library_lock) {
    const auto assets = register_adventurer();
    int names = 0;
    bool held = false;
    const an::NameOf before = an::name_resolver();
    an::set_name_resolver([&](const ecs::World&, ecs::Entity) {
        ++names;
        if (held) return std::string("Bone");
        auto entered = std::make_shared<std::promise<void>>();
        auto done = entered->get_future();
        std::thread([entered] { (void)an::stats(); entered->set_value(); }).detach();
        held = done.wait_for(std::chrono::seconds(5)) != std::future_status::ready;
        return std::string("Bone");
    });
    const an::PoseClip clips[]{{assets.clip_ids[1], 0.25f}};
    const auto constrained = [](ecs::World& w, ecs::Entity e, ecs::Entity source) {
        (void)w.add(e, ecs::type_id<an::TransformConstraint>());
        an::ConstraintSource s;
        s.entity.id = source.id();
        s.weight = 1;
        w.get<an::TransformConstraint>(e)->sources.push_back(s);
    };
    using Path = std::function<void(ecs::World&, ecs::Entity actor, ecs::Entity bone)>;
    const std::pair<const char*, Path> paths[] = {
        {"tick_world", [](auto& w, auto, auto) { an::tick_world(w, 1.0 / 60); }},
        {"definition_of", [](auto& w, auto e, auto) { JAGE_CHECK(an::definition_of(w, e) != nullptr); }},
        {"bone_entity", [](auto& w, auto e, auto) { (void)an::bone_entity(w, e, "Bone"); }},
        {"step_animator", [](auto& w, auto e, auto) { JAGE_CHECK(an::step_animator(w, e, 1.0 / 60)); }},
        {"fixed_model_pose", [](auto& w, auto e, auto) { an::Pose p; (void)an::fixed_model_pose(w, e, p); }},
        {"can_mirror", [](auto& w, auto e, auto) { (void)an::can_mirror(w, e); }},
        {"can_mirror without an animator", [](auto& w, auto e, auto) { (void)w.remove(e, ecs::type_id<an::Animator>()); (void)an::can_mirror(w, e); }},
        {"set_pose_override", [&](auto& w, auto e, auto) { JAGE_CHECK(an::set_pose_override(w, e, clips, 1)); }},
        {"a constraint cycle", [&](auto& w, auto e, auto b) { constrained(w, e, b); constrained(w, b, e); an::present_world(w, 0, 0); }},
    };
    for (const auto& [what, run] : paths) {
        ecs::World world;
        const auto actor = character(world, assets, {});
        (void)world.add(actor, ecs::type_id<an::AnimatorState>());
        const auto bone = world.create<sc::Transform>();
        ecs::set_parent(world, bone, actor);
        names = 0;
        held = false;
        run(world, actor, bone);
        if (names == 0 || held) std::printf("    %s: %d names, %s\n", what, names, held ? "under the library's lock" : "lock free");
        JAGE_CHECK(names > 0 && !held);
        an::forget_world(world);
    }
    an::set_name_resolver(before);
    an::reset_system();
}

JAGE_TEST(system, a_prepared_clip_keeps_its_motion_after_the_source_changes) {
    const auto assets = register_adventurer();
    an::Clip owned;
    JAGE_CHECK(an::copy_clip(assets.clip_ids[1], owned));
    const auto* walk = clip_named(assets.clips, "Walk");
    an::reset_system();
    JAGE_CHECK(walk && owned.duration == walk->duration && owned.duration > 0);
    JAGE_CHECK(!an::copy_clip(0, owned) && owned.duration > 0);
}

JAGE_TEST(system, pose_override_blends_over_the_graph_once_and_keeps_tier_a) {
    const auto assets = register_adventurer();
    ecs::World world;
    const auto actor = character(world, assets, {1, 0, 0});
    const auto* walk = clip_named(assets.clips, "Walk");
    JAGE_CHECK(walk);
    if (!walk) return;
    an::tick_world(world, 1.0 / 60);
    an::present_world(world, 0, 0);
    const auto before = ecs::world_hash(world);
    const auto graph = an::last_pose(world, actor);
    const auto definition = an::definition_of(world, actor);
    JAGE_CHECK(definition && !graph.empty());
    if (!definition || graph.empty()) return;
    auto sample = definition->skeleton.rest;
    an::sample(*walk, an::bind_clip(*walk, definition->skeleton), 0.25f, sample);
    const an::PoseClip clips[]{{assets.clip_ids[1], 0.25f}};
    const auto equal = [](const an::Pose& a, const an::Pose& b) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (an::length(an::sub(a[i].t, b[i].t)) > 1e-5f || an::length(an::sub(a[i].s, b[i].s)) > 1e-5f ||
                std::abs(an::qdot(a[i].r, b[i].r)) < 0.99999f) return false;
        return true;
    };
    JAGE_CHECK(an::set_pose_override(world, actor, clips, 1));
    an::present_world(world, 0, 0);
    JAGE_CHECK(equal(an::last_pose(world, actor), sample) && !equal(graph, sample));
    JAGE_CHECK(an::set_pose_override(world, actor, clips, 0.5f));
    an::present_world(world, 0, 0);
    an::Pose half;
    an::blend(half, graph, sample, 0.5f);
    JAGE_CHECK(equal(an::last_pose(world, actor), half));
    an::present_world(world, 0, 0);
    JAGE_CHECK(equal(an::last_pose(world, actor), graph) && ecs::world_hash(world) == before);
    an::reset_system();
}

JAGE_TEST(system, an_ended_pose_override_keeps_no_layer_once_its_release_frame_has_passed) {
    const auto assets = register_adventurer();
    ecs::World world;
    const auto actor = character(world, assets, {1, 0, 0});
    an::tick_world(world, 1.0 / 60);
    const an::PoseClip clips[]{{assets.clip_ids[1], 0.25f}};
    JAGE_CHECK(an::set_pose_override(world, actor, clips, 1));
    an::present_world(world, 0, 0);
    JAGE_CHECK(an::stats().pose_layers == 1);
    an::present_world(world, 0, 0);
    JAGE_CHECK(an::stats().pose_layers == 1);
    an::present_world(world, 0, 0);
    JAGE_CHECK(an::stats().pose_layers == 0);
    JAGE_CHECK(an::set_pose_override(world, actor, clips, 1));
    an::present_world(world, 0, 0);
    JAGE_CHECK(an::stats().pose_layers == 1);
    an::reset_system();
}

JAGE_TEST(system, presenting_frames_leaves_the_world_hash_of_a_converted_rig_alone) {
    jage::renderer::link_renderer_components();
    const Library lib = register_adventurer();
    an::PartCatalog catalog;
    catalog.name = "wardrobe";
    catalog.parts.push_back(an::Part{"tunic", "torso", {"torso"}, {}, {{"00000000000000a1", ""}}});
    catalog.parts.push_back(an::Part{"boots", "feet", {"feet"}, {}, {{"00000000000000a4", ""}}});
    an::register_catalog(0x6a40, catalog);
    auto build = [&](ecs::World& w) {
        const ecs::Entity root = character(w, lib, {1, 0, 2});
        // the rig as a converted scene holds it: one entity per bone, named, at its rest
        std::vector<ecs::Entity> bones;
        const an::Skeleton& sk = lib.avatar.skeleton;
        for (std::size_t b = 0; b < sk.size(); ++b) {
            const ecs::Entity e = w.create<sc::Transform, sc::LocalToWorld, sc::EntityName>();
            w.get<sc::Transform>(e)->position = sk.rest[b].t;
            w.get<sc::Transform>(e)->rotation = sk.rest[b].r;
            w.get<sc::Transform>(e)->scale = sk.rest[b].s;
            w.get<sc::EntityName>(e)->name = jage::schema::intern(sk.names[b]);
            (void)ecs::set_parent(w, e, sk.parents[b] >= 0 ? bones[static_cast<std::size_t>(sk.parents[b])] : root);
            bones.push_back(e);
        }
        (void)w.add(root, ecs::type_id<an::Appearance>());
        an::Appearance* app = w.get<an::Appearance>(root);
        app->catalog.id = 0x6a40;
        app->parts.push_back(jage::schema::intern("tunic"));
        app->parts.push_back(jage::schema::intern("boots"));
        return std::make_pair(root, bones);
    };
    ecs::World plain, shown;
    const auto [plain_root, plain_bones] = build(plain);
    const auto [shown_root, shown_bones] = build(shown);
    const float dt = 1.0f / 60.0f;
    for (int k = 0; k < 90; ++k) {
        for (ecs::World* w : {&plain, &shown}) {
            const ecs::Entity root = w == &plain ? plain_root : shown_root;
            if (an::AnimatorState* s = w->get<an::AnimatorState>(root); s != nullptr && !s->parameters.empty()) s->parameters[0] = k > 20 ? 1.0f : 0.0f;
            an::tick_world(*w, static_cast<double>(dt));
        }
        an::present_world(shown, 0.5f, dt);
        an::present_world(shown, 1.0f, dt);
    }
    JAGE_CHECK(ecs::world_hash(plain) == ecs::world_hash(shown));
    // the presentation posed the bones without touching them: a presented world differs from the bone's own
    const an::Presented p = an::presented(shown);
    JAGE_CHECK(p.worlds != nullptr && p.worlds->size() >= shown_bones.size());
    bool moved = false;
    for (const ecs::Entity b : shown_bones) if (const auto it = p.worlds->find(b.id()); it != p.worlds->end()) moved = moved || std::fabs(it->second.m[13] - sc::world_of(shown, b).m[13]) > 1e-4f || std::fabs(it->second.m[12] - sc::world_of(shown, b).m[12]) > 1e-4f;
    JAGE_CHECK(moved);
    // the parts are entities of the world, made on the tick
    std::size_t parts = 0;
    for (const jage::schema::EntityRef c : ecs::children_of(shown, shown_root)) if (const auto* n = shown.get_read<sc::EntityName>(ecs::Entity::from_id(c.id))) parts += std::string_view(jage::schema::intern_text(n->name)).starts_with("part:") ? 1 : 0;
    JAGE_CHECK(parts == 2);
}

namespace {
// the adventurer copied into a fresh project and scanned
jage::test::TempDir adventurer_project(const char* tag) {
    jage::test::TempDir root_dir(tag, false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "demo", error));
    std::vector<std::uint8_t> glb;
    JAGE_CHECK(jage::platform::read_file(fixture("adventurer.glb"), glb));
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(root, "assets/animals")) && jage::platform::write_file(jage::platform::join(root, "assets/animals/adventurer.glb"), glb));
    { jage::assets::Database db(root); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
    return root_dir;
}
struct WarningCapture {
    std::mutex lock;
    std::vector<std::string> lines;
};
}  // namespace

// A take that does not load is one warning per graph, motion and reason, naming the model path and the clip, and no "missing" line.
JAGE_TEST(system, a_take_that_does_not_load_is_named_once_by_model_path_and_clip) {
    an::reset_system();
    const jage::test::TempDir root_dir = adventurer_project("anim-take-named");
    const std::string& root = root_dir.path();
    std::uint64_t walk = 0, run = 0;
    const std::uint64_t stray = 0x5eed00000000a11cull;
    {
        // the manifest names a take Run that the model does not have
        jage::assets::Manifest manifest;
        JAGE_CHECK(manifest.load(jage::platform::join(root, "assets.manifest.json")));
        const jage::assets::ManifestEntry* found = manifest.find_path("animals/adventurer.glb");
        jage::assets::ManifestEntry* e = found != nullptr ? manifest.find(found->id) : nullptr;
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        for (const jage::assets::SubAsset& s : e->subassets) if (s.name == "clip:Walk") walk = s.id.value;
        run = jage::assets::AssetId::sub(e->id, "clip:Run").value;
        e->subassets.push_back(jage::assets::SubAsset{"clip:Run", jage::assets::AssetId{run}});
        manifest.touch(e->id);
        JAGE_CHECK(manifest.save());
    }
    JAGE_CHECK(walk != 0);
    an::bind_project(root);
    const std::uint64_t ids[] = {walk, stray, run};
    const char* const names[] = {"Walk", "Stray", "Run"};
    an::register_graph(0x6b00, locomotion_graph(ids, names));
    WarningCapture cap;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity != jage::core::Severity::Warning || d.subsystem != "animation") return;
        WarningCapture& c = *static_cast<WarningCapture*>(u);
        const std::lock_guard<std::mutex> hold(c.lock);
        c.lines.emplace_back(d.message);
    }, &cap);
    {
        // two animators of the graph, each bound and ticked
        ecs::World w;
        for (int i = 0; i < 2; ++i) {
            const ecs::Entity e = w.create<an::Animator, sc::Transform, sc::LocalToWorld>();
            w.get<an::Animator>(e)->graph.id = 0x6b00;
        }
        for (int k = 0; k < 3; ++k) an::tick_world(w, 1.0 / 60.0);
    }
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    an::bind_project("");
    std::size_t run_lines = 0, stray_lines = 0, missing = 0;
    for (const std::string& l : cap.lines) {
        std::printf("    %s\n", l.c_str());
        run_lines += l.find("motion Run: clip animals/adventurer.glb clip:Run (" + hex(run) + ") did not load: animals/adventurer.glb has no clip Run (the manifest names it; rescan the assets)") != std::string::npos ? 1 : 0;
        stray_lines += l.find("motion Stray: clip asset " + hex(stray) + " (not in the manifest) (" + hex(stray) + ") did not load: clip " + hex(stray) + " is in no manifest entry") != std::string::npos ? 1 : 0;
        missing += l.find("missing") != std::string::npos ? 1 : 0;
    }
    JAGE_CHECK(run_lines == 1 && stray_lines == 1 && missing == 0 && cap.lines.size() == 2);
}

// A take derived before the model loader changed is derived again: its key holds the model importer version.
JAGE_TEST(system, a_take_derived_before_a_loader_change_is_derived_again) {
    const jage::test::TempDir root_dir = adventurer_project("anim-take-rederived");
    const std::string& root = root_dir.path();
    std::vector<std::uint8_t> glb;
    JAGE_CHECK(jage::platform::read_file(fixture("adventurer.glb"), glb));
    j::Object written;
    jage::assets::write_model_import_settings(jage::assets::ModelImportSettings{}, written);
    const auto settings = j::write(j::Value(std::move(written)));
    an::Clip stale;
    stale.name = "stale";
    stale.duration = 99;
    {
        jage::assets::DerivationCache cache(jage::platform::join(root, "cache/derived"));
        // The key before the importer version entered it, and the last encoder that always took 30 samples a second.
        for (const std::uint64_t version : {4u, 9u}) {
            jage::assets::DerivationKey old;
            old.input("source", jage::core::sha256(glb));
            old.input("clip", "Walk");
            old.input("encoder", "jage-clip");
            old.input("version", version);
            old.input("settings", settings);
            if (version == 9) old.input("importer", static_cast<std::uint64_t>(jage::assets::kModelImporterVersion));
            JAGE_CHECK(cache.write(old.finish(), an::serialize_clip(stale)));
        }
    }
    std::vector<std::string> files;
    std::string error;
    JAGE_CHECK(an::derive_model_clips(root, "animals/adventurer.glb", files, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    std::vector<std::uint8_t> bytes;
    an::Clip walk;
    JAGE_CHECK(files.size() == 3 && jage::platform::read_file(files[1], bytes) && an::deserialize_clip(bytes, walk));
    std::printf("    Walk derived as \"%s\", %.3f s\n", walk.name.c_str(), static_cast<double>(walk.duration));
    JAGE_CHECK(walk.name == "Walk" && walk.duration > 0.5f && walk.duration < 2.0f);
}

namespace {
// A triangle on the bone "Hip" that the take "Lift" raises by 0.2 m in two seconds; changed, on a bone "Chest" below it, by 1.2 m.
// With more takes, "Lift1" goes twice as high and "Lift2" three times.
std::vector<std::uint8_t> lifted_model(bool changed, int takes = 1) {
    namespace a = jage::assets;
    a::Model model;
    a::MeshPrimitive part;
    part.name = "Body";
    part.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    part.normals.assign(3, {0, 0, 1});
    part.indices = {0, 1, 2};
    part.bounds_max = {1, 1, 0};
    for (int i = 0; i < 3; ++i) {
        part.joints.insert(part.joints.end(), {static_cast<std::uint16_t>(changed ? 1 : 0), 0, 0, 0});
        part.weights.insert(part.weights.end(), {1, 0, 0, 0});
    }
    model.meshes.push_back(a::MeshData{"Body", {part}});
    model.nodes.resize(changed ? 3 : 2);
    model.nodes[0].name = "Body";
    model.nodes[0].mesh = model.nodes[0].skin = 0;
    model.nodes[1].name = "Hip";
    model.roots = {0, 1};
    model.skins.push_back(a::SkinData{"Rig", {1}, {a::Mat4{}}, 1});
    if (changed) {
        model.nodes[1].children = {2};
        model.nodes[2].name = "Chest";
        model.nodes[2].parent = 1;
        model.skins[0].joints.push_back(2);
        model.skins[0].inverse_bind.emplace_back();
    }
    for (int k = 0; k < takes; ++k) {
        a::AnimationChannel lift;
        lift.node = changed ? 2 : 1;
        lift.times = {0, 2};
        lift.values = {0, 0, 0, 0, (changed ? 1.2f : 0.2f) * static_cast<float>(k + 1), 0};
        a::ClipData& take = model.clips.emplace_back();
        take.name = k == 0 ? "Lift" : "Lift" + std::to_string(k);
        take.duration = 2;
        take.channels = {lift};
    }
    return a::save_glb(model);
}
// models/body.glb of a project, written and imported.
jage::assets::AssetRecord import_body(const std::string& root, const std::vector<std::uint8_t>& glb) {
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(root, "assets/models/body.glb"), glb));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const auto record = db.find_path("models/body.glb");
    JAGE_CHECK(record != nullptr);
    return record != nullptr ? *record : jage::assets::AssetRecord{};
}
std::uint64_t sub_asset(const jage::assets::AssetRecord& r, std::string_view name) {
    for (const jage::assets::SubAsset& s : r.subassets) if (s.name == name) return s.id.value;
    return 0;
}
}  // namespace

// Bug: the library kept the takes, the rig and the joints of a model that was imported again. The reload reads them beside the frames; taken
// over, a world that stands still shows the new take on the new rig at the clock it had, and a renderer with the earlier joints keeps a pose.
JAGE_TEST(system, a_model_imported_again_rebinds_its_animators_and_keeps_their_clock) {
    an::reset_system();
    const jage::test::TempDir root_dir("anim-model-again", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "demo", error) && jage::platform::create_directories(jage::platform::join(root, "assets/models")));
    const jage::assets::AssetRecord first = import_body(root, lifted_model(false));
    const std::uint64_t mesh = sub_asset(first, "mesh:Body"), clip = sub_asset(first, "clip:Lift");
    JAGE_CHECK(mesh != 0 && clip != 0);
    an::bind_project(root);
    const std::uint64_t ids[] = {clip};
    const char* const names[] = {"Lift"};
    an::register_graph(0x6b01, locomotion_graph(ids, names));
    ecs::World w;
    const ecs::Entity e = w.create<an::Animator, sc::Transform, sc::LocalToWorld, jage::renderer::SkinnedMesh>();
    w.get<an::Animator>(e)->graph.id = 0x6b01;
    for (int k = 0; k < 60; ++k) an::tick_world(w, 1.0 / 60.0);
    // how high the last joint of a mesh with `count` of them stands in a picture between two steps
    const auto height = [&](std::size_t count) {
        std::vector<sc::Mat4> bones(count);
        an::present_world(w, 1.0f, 0);
        return an::model_bones(w, e, mesh, bones) ? bones.back().m[13] : -1.0f;
    };
    const auto clock = [&] { const auto* s = w.get_read<an::AnimatorState>(e); return s != nullptr && !s->layers.empty() ? s->layers[0].time : jage::core::LoopTime{-1, 0}; };
    const float low = height(1);
    const jage::core::LoopTime at = clock();
    const jage::assets::AssetRecord second = import_body(root, lifted_model(true));
    const std::function<void()> take = an::read_model_reload(root, second, mesh, {"Hip", "Chest"});
    const float held = height(1);
    JAGE_CHECK(take != nullptr && held == low);
    if (take == nullptr) return;
    take();
    const float high = height(2), other = height(1);
    std::printf("    the take holds the bone at %.4f m, after the import at %.4f, a renderer with the earlier mesh gets %.4f\n", static_cast<double>(low), static_cast<double>(high), static_cast<double>(other));
    JAGE_CHECK(low > 0.05f && std::fabs(high - 6 * low) < 0.01f && other >= 0 && clock() == at);
    const std::function<void()> again = an::read_model_reload(root, second, mesh, {"Hip", "Chest"});
    if (again != nullptr) again();
    JAGE_CHECK(height(2) == high && clock() == at);
    an::bind_project("");
    an::reset_system();
}

// A model of which a figure uses three takes, imported again while it plays: the figure shows each take as it is now, and the file is read and parsed once for them.
JAGE_TEST(system, a_model_imported_again_is_read_once_for_all_the_takes_in_use) {
    an::reset_system();
    const jage::test::TempDir root_dir("anim-takes-again", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "demo", error) && jage::platform::create_directories(jage::platform::join(root, "assets/models")));
    const jage::assets::AssetRecord first = import_body(root, lifted_model(false, 3));
    const char* const names[] = {"Lift", "Lift1", "Lift2"};
    std::uint64_t ids[3];
    for (int k = 0; k < 3; ++k) ids[k] = sub_asset(first, std::string("clip:") + names[k]);
    const std::uint64_t mesh = sub_asset(first, "mesh:Body");
    JAGE_CHECK(mesh != 0 && ids[0] != 0 && ids[1] != 0 && ids[2] != 0);
    an::bind_project(root);
    an::register_graph(0x6b02, locomotion_graph(ids, names));
    ecs::World w;
    const ecs::Entity e = w.create<an::Animator, sc::Transform, sc::LocalToWorld, jage::renderer::SkinnedMesh>();
    w.get<an::Animator>(e)->graph.id = 0x6b02;
    // the last joint's height over the share of the take that has passed: the take's own height
    const auto height = [&](std::size_t count) {
        std::vector<sc::Mat4> bones(count);
        an::present_world(w, 1.0f, 0);
        const auto* s = w.get_read<an::AnimatorState>(e);
        if (s == nullptr || s->layers.empty() || !an::model_bones(w, e, mesh, bones)) return -1.0f;
        return bones.back().m[13] / static_cast<float>(static_cast<double>(s->layers[0].time.fraction) / jage::core::kTwo64);
    };
    const auto steps = [&](int n) { for (int k = 0; k < n; ++k) an::tick_world(w, 1.0 / 60.0); };
    steps(30);
    const float before = height(1);
    const std::uint64_t read = an::model_sources_read(), parsed = an::model_sources_parsed();
    const std::function<void()> take = an::read_model_reload(root, import_body(root, lifted_model(true, 3)), mesh, {"Hip", "Chest"});
    JAGE_CHECK(take != nullptr);
    if (take == nullptr) return;
    take();
    float after[3] = {height(2), 0, 0};
    for (int k = 1; k < 3; ++k) {
        w.get<an::AnimatorState>(e)->parameters[static_cast<std::size_t>(k - 1)] = 1;  // on by Speed, then by Attack
        steps(20);
        after[k] = height(2);
    }
    const std::uint64_t reads = an::model_sources_read() - read, parses = an::model_sources_parsed() - parsed;
    std::printf("    a take of %.3f m, imported again %.3f, %.3f and %.3f m: %llu reads, %llu parses\n", static_cast<double>(before), static_cast<double>(after[0]), static_cast<double>(after[1]), static_cast<double>(after[2]),
                static_cast<unsigned long long>(reads), static_cast<unsigned long long>(parses));
    JAGE_CHECK(std::fabs(before - 0.2f) < 0.01f);
    for (int k = 0; k < 3; ++k) JAGE_CHECK(std::fabs(after[k] - 1.2f * static_cast<float>(k + 1)) < 0.03f);
    JAGE_CHECK(reads == 1 && parses == 1);
    an::bind_project("");
    an::reset_system();
}

JAGE_TEST(acceptance, a_body_drives_a_named_bone_and_its_socket_until_disabled) {
    jage::core::ProfilerConsumer profiler;
    const auto lib = register_adventurer();
    ecs::World w;
    const auto actor = character(w, lib, {7, 0, 0});
    const auto body = w.create<sc::Transform, an::RagdollBone>();
    const auto name = jage::schema::intern(lib.avatar.skeleton.names[1]);
    JAGE_CHECK(ecs::set_parent(w, body, actor));
    w.get<sc::Transform>(body)->position = {-5, 4, 6};
    *w.get<an::RagdollBone>(body) = {{actor.id()}, name};
    const auto socket = w.create<sc::Transform, an::Attachment>();
    w.get<an::Attachment>(socket)->character.id = actor.id();
    w.get<an::Attachment>(socket)->bone = name;
    sc::TransformSystem transforms;
    const auto frame = [&] {
        an::tick_world(w, 1.0 / 60);
        (void)transforms.update(w);
        an::present_world(w, 1, 1.0f / 60);
        const auto* worlds = an::presented(w).worlds;
        JAGE_CHECK(worlds && worlds->contains(socket.id()));
        return worlds && worlds->contains(socket.id()) ? worlds->at(socket.id()).m[12] : -1000.0f;
    };
    const auto driven_x = frame();
    const auto ns = jage::core::latest_value("animation.ragdoll", false);
    std::printf("    animation.ragdoll %lld ns\n", static_cast<long long>(ns));
    JAGE_CHECK(ns >= 0);
    std::printf("    socket x %.6f, body x %.6f\n", static_cast<double>(driven_x), static_cast<double>(sc::world_of(w, body).m[12]));
    JAGE_CHECK(std::abs(driven_x - 2) < 0.0001f);
    w.set_enabled(body, false);
    JAGE_CHECK(frame() > 5);
}

namespace {
struct LodScene {
    Library lib = register_adventurer();
    ecs::World world;
    ecs::Entity settings = world.create<an::AnimationBudget>();
    LodScene() {
        an::set_lod_view_source([](ecs::World&) {
            return [](an::Vec3 p, float radius) {
                return an::LodProjection{an::length(p), radius / std::max(1.0f, p.z), p.z > 0};
            };
        });
    }
    ~LodScene() {
        an::set_lod_view_source({});
        an::set_budget({});
        an::forget_world(world);
    }
    ecs::Entity actor(float z) {
        const auto e = character(world, lib, {0, 0, z});
        (void)world.add(e, ecs::type_id<an::AnimationLod>());
        world.get<an::Animator>(e)->culling_mode = an::AnimatorCulling::CullUpdateTransforms;
        world.get<an::AnimationLod>(e)->cost_us = 12;
        return e;
    }
    void frame() {
        an::tick_world(world, 1.0 / 60);
        an::present_world(world, 1, 1.0f / 60);
    }
};

constexpr int kFrameBudget = 2400;

struct PoseTimes { double median = 0, p95 = 0; };

PoseTimes measure_walks(bool layered = false, bool full = false) {
    LodScene scene;
    auto& w = scene.world;
    const auto* walk = clip_named(scene.lib.clips, "Walk");
    JAGE_CHECK(walk != nullptr);
    if (!walk) return {};
    an::register_clip(scene.lib.clip_ids[0], *walk);
    if (layered) {
        const char* names[] = {"Idle", "Walk", "Attack"};
        auto graph = locomotion_graph(scene.lib.clip_ids, names);
        an::Motion tree;
        tree.name = "Movement";
        tree.parameter = "Speed";
        tree.param = 0;
        tree.children.resize(2);
        tree.children[0].motion = 1;
        tree.children[1].motion = 2;
        tree.children[1].threshold = 1;
        graph.motions.push_back(tree);
        graph.parameters[0].default_value = 0.4f;
        graph.layers.front().states.front().motion = 3;
        for (const auto* name : {"Arms", "Head"}) {
            auto layer = graph.layers.front();
            layer.name = name;
            graph.layers.push_back(layer);
        }
        an::register_graph(scene.lib.graph, graph);
    }
    an::Budget mode;
    mode.lod_enabled = !full;
    if (full) mode.full_characters = 500;
    an::set_budget(mode);
    w.get<an::AnimationBudget>(scene.settings)->frame_us = kFrameBudget;
    std::vector<ecs::Entity> actors;
    for (int i = 0; i < 500; ++i) actors.push_back(scene.actor(i < 20 ? 5.0f : i < 180 ? 30.0f : 80.0f));
    if (layered) for (auto e : actors) {
        auto& lod = *w.get<an::AnimationLod>(e);
        lod.medium.layers = lod.distant.layers = 3;
        w.get<an::Animator>(e)->speed = 0.8f + static_cast<float>(e.index % 500) / 1250;
    }
    w.get<an::AnimationBudget>(scene.settings)->local_player.id = actors.front().id();
    std::vector<double> times;
    float worst = 0;
    std::uint32_t peak = 0, fewest = 500;
    int interpolations = 0;
    bool within = true, complete = true, moving = false;
    jobs::start(4);
    an::Pose reference, model, previous;
    for (int i = 0; i < 132; ++i) {
        scene.frame();
        const auto s = an::stats();
        if (i == 0) JAGE_CHECK(s.evaluated == 500 && (full || s.reserved_us == 6000));
        if (i < 12) continue;
        within &= full ? s.evaluated == 500 : s.budget_us == kFrameBudget && s.protected_poses == 1 && s.reserved_us <= kFrameBudget && s.evaluated <= 200;
        times.push_back(static_cast<double>(s.pose_ns) / 1000.0);
        peak = std::max(peak, s.evaluated);
        fewest = std::min(fewest, s.evaluated);
        interpolations += static_cast<int>(s.interpolated);
        scene.lib.avatar.skeleton.to_model(an::last_pose(w, actors.front()), reference);
        for (auto e : actors) {
            const an::Pose actual = an::last_pose(w, e);
            if (actual.empty() || actual.size() != reference.size()) { complete = false; continue; }
            if (layered) {
                an::Pose expected;
                an::evaluate(*an::definition_of(w, e), *w.get_read<an::AnimatorState>(e), 1, false, expected);
                scene.lib.avatar.skeleton.to_model(expected, reference);
            }
            scene.lib.avatar.skeleton.to_model(actual, model);
            for (std::size_t b = 0; b < model.size(); ++b) worst = std::max(worst, an::length(an::sub(model[b].t, reference[b].t)));
            if (e == actors.back()) {
                if (!previous.empty() && std::memcmp(previous.data(), actual.data(), actual.size() * sizeof(an::Bone)) != 0) moving = true;
                previous = actual;
            }
        }
    }
    jobs::stop();
    std::sort(times.begin(), times.end());
    std::printf("    %s %s ", layered ? "layered" : "walk", full ? "full" : "scheduled");
    std::printf("500 actors, %u..%u evaluations, %d interpolations, pose median %.1f p95 %.1f peak %.1f us / %d us, worst %.3f mm\n",
                fewest, peak, interpolations, times[60], times[114], times.back(), kFrameBudget, static_cast<double>(worst) * 1000);
    JAGE_CHECK(within && complete && moving && fewest >= 20 && (full || interpolations > 20000));
    JAGE_CHECK(full ? worst == 0 : worst < 0.060f && worst > 0);
    return {times[60], times[114]};
}
}  // namespace

JAGE_TEST(lod, five_hundred_actors_interpolate_within_the_pose_budget) {
    jage::test::timing_holds("animation.lod 500 walkers", "p95 below 2400 us and median below 90% of full rate", [] {
        const auto scheduled = measure_walks();
        const auto full = measure_walks(false, true);
        const double ratio = scheduled.median / std::max(0.001, full.median);
        return jage::test::TimingMeasure{scheduled.p95 < kFrameBudget && ratio < 0.9,
                                         std::to_string(scheduled.p95) + " us p95, median ratio " + std::to_string(ratio)};
    });
}

JAGE_TEST(lod, layered_blend_trees_keep_their_own_clocks) {
    (void)measure_walks(true);
    (void)measure_walks(true, true);
}

JAGE_TEST(lod, events_and_root_steps_survive_every_tier_and_hidden_frames) {
    LodScene scene;
    auto& w = scene.world;
    an::Clip clip;
    clip.duration = 1;
    clip.sample_rate = 60;
    clip.frames = 61;
    clip.settings.loop = true;
    clip.events = {{0.125f, "plant", 0, 0, {}}, {0.725f, "lift", 0, 0, {}}};
    for (int i = 0; i <= 60; ++i) clip.motion.push_back({{static_cast<float>(i) / 60, 0, 0}, {}});
    an::register_clip(scene.lib.clip_ids[0], clip);
    const ecs::Entity actors[] = {scene.actor(5), scene.actor(30), scene.actor(80), scene.actor(-10)};
    int events[4]{};
    for (int i = 0; i < 4; ++i) {
        auto* a = w.get<an::Animator>(actors[i]);
        a->apply_root_motion = true;
        a->root_motion_mode = an::RootMotionMode::Expose;
        w.set_shared(actors[i], sim::SimulationLod{static_cast<unsigned>(i), i == 3 ? 1u : 0u}.shared());
    }
    ecs::QueryDesc desc;
    desc.all = {ecs::type_id<an::Animator>()};
    desc.shared_types = {ecs::type_id<sim::SimulationLod>()};
    ecs::Query query(w, desc);
    unsigned calls[4]{};
    sim::Simulation session(w, 60);
    sim::System rates;
    rates.name = "test.rates";
    rates.query = &query;
    rates.reads = desc.all;
    rates.user = calls;
    rates.each = [](ecs::World&, ecs::ChunkView& v, const sim::Tick&, void* user) {
        const auto rate = sim::SimulationLod::unpack(v.shared_value(ecs::type_id<sim::SimulationLod>()));
        if (rate.period < 4) static_cast<unsigned*>(user)[rate.period] += v.count;
    };
    JAGE_CHECK(session.add(rates) != sim::kNoSystem);
    bool steps = true, hidden = true;
    for (int frame = 0; frame < 120; ++frame) {
        JAGE_CHECK(session.run(1) == 1);
        session.present(16666667, 1.0);
        hidden &= an::stats().hidden == 1 && an::last_pose(w, actors[3]).empty();
        for (int i = 0; i < 4; ++i) {
            const auto* motion = w.get_read<an::RootMotion>(actors[i]);
            const auto* fired = w.get_read<an::AnimationEvents>(actors[i]);
            steps &= motion != nullptr && std::abs(motion->delta_position.x - 1.0f / 60) < 1e-5f;
            if (fired != nullptr) events[i] += static_cast<int>(fired->events.size());
        }
    }
    std::printf("    simulation chunk runs %u %u %u %u, events %d %d %d %d\n",
                calls[0], calls[1], calls[2], calls[3], events[0], events[1], events[2], events[3]);
    JAGE_CHECK(calls[0] == 0 && calls[1] == 120 && calls[2] == 60 && calls[3] == 40);
    JAGE_CHECK(hidden);
    JAGE_CHECK(steps);
    for (int total : events) JAGE_CHECK(total == 4);
}

// Root motion the animator applies moves a body that stands by its WorldPosition, which would otherwise put it back.
JAGE_TEST(lod, applied_root_motion_moves_the_world_position) {
    LodScene scene;
    auto& w = scene.world;
    an::Clip clip;
    clip.duration = 1;
    clip.sample_rate = 60;
    clip.frames = 61;
    clip.settings.loop = true;
    for (int i = 0; i <= 60; ++i) clip.motion.push_back({{static_cast<float>(i) / 60, 0, 0}, {}});
    an::register_clip(scene.lib.clip_ids[0], clip);
    const ecs::Entity walks = scene.actor(5);
    JAGE_CHECK(w.add(walks, ecs::type_id<sc::WorldPosition>()));
    const jage::schema::Vec3 from = w.get_read<sc::Transform>(walks)->position;
    w.get<sc::WorldPosition>(walks)->ecef = {static_cast<double>(from.x), static_cast<double>(from.y), static_cast<double>(from.z)};
    w.get<an::Animator>(walks)->apply_root_motion = true;
    w.get<an::Animator>(walks)->root_motion_mode = an::RootMotionMode::Apply;
    const auto together = [&](double x) {
        const auto* t = w.get_read<sc::Transform>(walks);
        const auto* at = w.get_read<sc::WorldPosition>(walks);
        return std::abs(at->ecef.x - static_cast<double>(from.x) - x) < 1e-4 && at->ecef.x == static_cast<double>(t->position.x) && at->ecef.z == static_cast<double>(t->position.z);
    };
    for (int i = 0; i < 30; ++i) an::tick_world(w, 1.0 / 60);
    JAGE_CHECK(together(0.5));
    JAGE_CHECK(an::step_animator(w, walks, 0.25));
    JAGE_CHECK(together(0.75));
    // a place the game writes into the WorldPosition is where the next step starts
    sc::set_world_space(w, sc::WorldSpace::Flat);
    w.get<sc::WorldPosition>(walks)->ecef.x += 100;
    for (int i = 0; i < 15; ++i) an::tick_world(w, 1.0 / 60);
    JAGE_CHECK(together(101));
    w.get<sc::WorldPosition>(walks)->ecef.x += 100;
    JAGE_CHECK(an::step_animator(w, walks, 0.25));
    JAGE_CHECK(together(201.25));
}

JAGE_TEST(lod, full_reduced_and_headless_worlds_have_identical_simulation_and_crowd_phase) {
    LodScene scene;
    ecs::World full, server;
    for (auto* w : {&scene.world, &full, &server}) {
        if (w != &scene.world) (void)w->create<an::AnimationBudget>();
        for (float z : {5.0f, 35.0f, 90.0f, -12.0f}) {
            const auto e = character(*w, scene.lib, {0, 0, z});
            w->get<an::Animator>(e)->culling_mode = an::AnimatorCulling::CullUpdateTransforms;
        }
        for (int i = 0; i < 2; ++i) {
            auto* m = w->get<an::CrowdMember>(w->create<an::CrowdMember, sc::Transform>());
            m->clip.id = scene.lib.clip_ids[1];
            m->avatar.id = scene.lib.avatar_id;
        }
    }
    bool equal = true, reduced = false, shared = true;
    for (int i = 0; i < 90; ++i) {
        scene.frame();
        reduced |= an::stats().evaluated < 3 && an::stats().hidden == 1;
        const auto* shares = an::presented(scene.world).shares;
        shared &= shares != nullptr && shares->size() == 2 && shares->begin()->second == std::next(shares->begin())->second;
        an::Budget all;
        all.lod_enabled = false;
        an::set_budget(all);
        an::tick_world(full, 1.0 / 60);
        an::present_world(full, 1, 1.0f / 60);
        an::set_budget({});
        an::tick_world(server, 1.0 / 60);
        equal &= an::stats().evaluated == 4 && ecs::world_hash(scene.world) == ecs::world_hash(full) && ecs::world_hash(full) == ecs::world_hash(server);
    }
    JAGE_CHECK(reduced);
    JAGE_CHECK(equal);
    JAGE_CHECK(shared);
    an::forget_world(full);
    an::forget_world(server);
}

JAGE_TEST(lod, focus_priority_projected_size_and_reentry_select_the_pose_and_skin) {
    LodScene scene;
    auto& w = scene.world;
    an::register_clip(scene.lib.clip_ids[0], *clip_named(scene.lib.clips, "Walk"));
    const auto player = scene.actor(-2), target = scene.actor(120), small = scene.actor(35), large = scene.actor(36), important = scene.actor(37);
    auto* config = w.get<an::AnimationBudget>(scene.settings);
    config->local_player.id = player.id();
    config->camera_target.id = target.id();
    config->frame_us = 36;
    w.get<an::AnimationLod>(large)->radius = 10;
    w.get<an::AnimationLod>(important)->priority = 50;
    scene.frame();
    JAGE_CHECK(an::stats().evaluated == 5 && an::stats().reserved_us == 60);
    JAGE_CHECK(!an::last_pose(w, small).empty());
    w.get<an::AnimationLod>(small)->medium.period = 1;
    w.get<an::AnimationLod>(important)->medium.period = 1;
    const auto first = an::last_pose(w, important);
    scene.frame();
    JAGE_CHECK(an::stats().protected_poses == 2 && an::stats().postponed == 2 && an::stats().evaluated == 3);
    const auto second = an::last_pose(w, important);
    JAGE_CHECK(!first.empty() && first.size() == second.size() && std::memcmp(first.data(), second.data(), first.size() * sizeof(an::Bone)) != 0);
    config = w.get<an::AnimationBudget>(scene.settings);
    config->frame_us = 0;
    scene.frame();
    const auto* limits = an::presented(w).skin_limits;
    JAGE_CHECK(limits && limits->contains(small.id()) && limits->at(small.id()) == 4 && !limits->contains(large.id()) && !limits->contains(target.id()));
    w.get<sc::LocalToWorld>(small)->value = sc::Mat4::translation(0, 0, -30);
    scene.frame();
    JAGE_CHECK(an::stats().hidden == 1);
    w.get<sc::LocalToWorld>(small)->value = sc::Mat4::translation(0, 0, 35);
    scene.frame();
    const auto a = an::last_pose(w, small), b = an::last_pose(w, player);
    JAGE_CHECK(!a.empty() && a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(an::Bone)) == 0);
}

JAGE_TEST(lod, layer_limits_and_modifiers_change_only_the_presented_pose) {
    LodScene scene;
    auto& w = scene.world;
    const char* names[] = {"Idle", "Walk", "Attack"};
    auto graph = locomotion_graph(scene.lib.clip_ids, names);
    auto upper = graph.layers.front();
    upper.name = "Upper";
    upper.states.front().motion = 1;
    graph.layers.push_back(upper);
    an::register_graph(scene.lib.graph, graph);
    const auto actor = scene.actor(90);
    (void)w.add(actor, ecs::type_id<an::LookAt>());
    w.get<an::LookAt>(actor)->position = {2, 1, 91};
    scene.frame();
    const auto def = an::definition_of(w, actor);
    const auto* state = w.get_read<an::AnimatorState>(actor);
    JAGE_CHECK(def && state && state->layers.size() == 2);
    if (!def || !state) return;
    an::Pose base, both;
    an::evaluate(*def, *state, 1, false, base, 0, 1);
    an::evaluate(*def, *state, 1, false, both);
    const auto first = an::last_pose(w, actor);
    JAGE_CHECK(!first.empty() && first.size() == base.size() && std::memcmp(first.data(), base.data(), base.size() * sizeof(an::Bone)) == 0);
    JAGE_CHECK(std::memcmp(base.data(), both.data(), base.size() * sizeof(an::Bone)) != 0);
    w.get<an::AnimationLod>(actor)->distant = {1, 2, 1, true};
    an::present_world(w, 1, 1.0f / 60);
    const auto second = an::last_pose(w, actor);
    JAGE_CHECK(second.size() == both.size() && std::memcmp(second.data(), both.data(), both.size() * sizeof(an::Bone)) != 0);
}

JAGE_TEST(lod, a_teleport_or_clip_cut_discards_the_interpolation_pair) {
    LodScene scene;
    const auto actor = scene.actor(85);
    bool interpolated = false;
    for (int i = 0; i < 10; ++i) {
        scene.frame();
        interpolated |= an::stats().interpolated == 1;
    }
    JAGE_CHECK(interpolated);
    auto& w = scene.world;
    const auto exact = [&] {
        an::Pose reference;
        an::evaluate(*an::definition_of(w, actor), *w.get_read<an::AnimatorState>(actor), 1, false, reference);
        const auto actual = an::last_pose(w, actor);
        return !actual.empty() && actual.size() == reference.size() && std::memcmp(actual.data(), reference.data(), actual.size() * sizeof(an::Bone)) == 0;
    };
    w.get<sc::LocalToWorld>(actor)->value = sc::Mat4::translation(0, 0, 100);
    scene.frame();
    JAGE_CHECK(an::stats().evaluated == 1 && exact());
    auto& state = *w.get<an::AnimatorState>(actor);
    state.layers[0].state = 1;
    scene.frame();
    JAGE_CHECK(an::stats().evaluated == 1 && exact());
    state.layers[0].time = an::loop_time(0.75);
    scene.frame();
    JAGE_CHECK(an::stats().evaluated == 1 && exact());
    for (int i = 0; i < 10; ++i) scene.frame();
    an::present_world(w, 1, 1.0f / 60);
    JAGE_CHECK(exact());
}

JAGE_TEST(lod, contention_is_fair_and_gives_identical_poses_with_one_and_eight_workers) {
    const auto run = [](unsigned workers) {
        LodScene scene;
        jobs::start(workers);
        auto& w = scene.world;
        w.get<an::AnimationBudget>(scene.settings)->frame_us = 144;
        std::vector<ecs::Entity> actors;
        for (int i = 0; i < 48; ++i) actors.push_back(scene.actor(static_cast<float>(i + 1)));
        std::vector<an::Bone> frames;
        std::uint32_t peak = 0, interpolations = 0;
        an::Pose expected, actual, model;
        float worst = 0;
        an::register_clip(scene.lib.clip_ids[0], *clip_named(scene.lib.clips, "Walk"));
        bool all = true;
        for (int frame = 0; frame < 32; ++frame) {
            scene.frame();
            if (frame > 0) peak = std::max(peak, an::stats().evaluated);
            an::evaluate(*an::definition_of(w, actors.front()), *w.get_read<an::AnimatorState>(actors.front()), 1, false, expected);
            scene.lib.avatar.skeleton.to_model(expected, model);
            interpolations += an::stats().interpolated;
            for (auto e : actors) {
                const auto p = an::last_pose(w, e);
                all &= p.size() == model.size();
                if (frame >= 12 && p.size() == model.size()) {
                    scene.lib.avatar.skeleton.to_model(p, actual);
                    for (std::size_t b = 0; b < model.size(); ++b) worst = std::max(worst, an::length(an::sub(model[b].t, actual[b].t)));
                }
                frames.insert(frames.end(), p.begin(), p.end());
            }
        }
        jobs::stop();
        std::printf("    48 walkers, %u workers, 12 slots, worst %.3f mm\n", workers, static_cast<double>(worst) * 1000);
        JAGE_CHECK(worst > 0 && worst < 0.10f);
        JAGE_CHECK(peak == 12 && all && interpolations > 0);
        return frames;
    };
    const auto one = run(1), eight = run(8);
    JAGE_CHECK(!one.empty() && one.size() == eight.size() && std::memcmp(one.data(), eight.data(), one.size() * sizeof(an::Bone)) == 0);
}

JAGE_TEST(lod, first_visibility_and_progress_survive_an_exhausted_budget) {
    LodScene scene;
    auto& w = scene.world;
    const auto a = scene.actor(3), b = scene.actor(-4), c = scene.actor(5);
    auto& settings = *w.get<an::AnimationBudget>(scene.settings);
    settings.frame_us = 12;
    settings.local_player.id = a.id();
    scene.frame();
    JAGE_CHECK(!an::last_pose(w, c).empty() && an::last_pose(w, b).empty());
    w.get<sc::LocalToWorld>(b)->value = sc::Mat4::translation(0, 0, 4);
    scene.frame();
    const auto first = an::last_pose(w, b);
    JAGE_CHECK(!first.empty());
    for (int i = 0; i < 10; ++i) {
        scene.frame();
        JAGE_CHECK(an::stats().evaluated == 2 && an::stats().reserved_us == 24);
    }
    const auto last = an::last_pose(w, b);
    JAGE_CHECK(!first.empty() && first.size() == last.size() && std::memcmp(first.data(), last.data(), first.size() * sizeof(an::Bone)) != 0);
}

JAGE_TEST(lod, always_animate_uses_the_distant_tier_outside_the_view) {
    LodScene scene;
    const auto e = scene.actor(-4);
    scene.world.get<an::Animator>(e)->culling_mode = an::AnimatorCulling::AlwaysAnimate;
    scene.frame();
    const auto* caps = an::presented(scene.world).skin_limits;
    JAGE_CHECK(an::stats().hidden == 0 && caps && caps->contains(e.id()) && caps->at(e.id()) == 2);
    JAGE_CHECK(!an::last_pose(scene.world, e).empty());
}

JAGE_TEST(lod, tier_boundaries_have_hysteresis_and_zoom_can_rescue_a_distant_actor) {
    LodScene scene;
    const auto actor = scene.actor(24);
    an::LodProjection view{24, 0, true};
    an::set_lod_view_source([&](ecs::World&) { return [&](an::Vec3, float) { return view; }; });
    const auto cap = [&](float distance, float height = 0) {
        view = {distance, height, true};
        scene.frame();
        const auto* caps = an::presented(scene.world).skin_limits;
        return caps && caps->contains(actor.id()) ? caps->at(actor.id()) : 0u;
    };
    JAGE_CHECK(cap(24) == 0 && cap(26) == 0 && cap(28) == 4 && cap(24) == 4 && cap(22) == 0);
    JAGE_CHECK(cap(50) == 4 && cap(61) == 4 && cap(67) == 2 && cap(59) == 2 && cap(53) == 4);
    JAGE_CHECK(cap(120, 0.11f) == 4 && cap(120, 0.16f) == 4 && cap(120, 0.17f) == 0);
    JAGE_CHECK(cap(120, 0.14f) == 0 && cap(120, 0.13f) == 4 && cap(120, 0.024f) == 4);
    JAGE_CHECK(cap(120, 0.022f) == 2 && cap(120, 0.026f) == 2 && cap(120, 0.028f) == 4);
}

JAGE_TEST(lod, a_shared_crowd_palette_reserves_once_before_animators) {
    LodScene scene;
    auto& w = scene.world;
    for (int i = 0; i < 2; ++i) {
        const auto e = w.create<an::CrowdMember, an::AnimationLod, sc::Transform>();
        auto& m = *w.get<an::CrowdMember>(e);
        m.clip.id = scene.lib.clip_ids[1];
        m.avatar.id = scene.lib.avatar_id;
        w.get<an::AnimationLod>(e)->cost_us = 7;
    }
    (void)scene.actor(10);
    (void)scene.actor(11);
    w.get<an::AnimationBudget>(scene.settings)->frame_us = 24;
    scene.frame();
    scene.frame();
    JAGE_CHECK(an::stats().reserved_us == 19 && an::stats().postponed == 1);
}

JAGE_TEST(lod, a_distant_pose_override_shows_every_frame_and_its_release_returns_to_the_graph) {
    LodScene scene;
    const auto actor = scene.actor(85);
    auto& w = scene.world;
    for (int i = 0; i < 10; ++i) scene.frame();
    const auto same = [](const an::Pose& a, const an::Pose& b) {
        if (a.empty() || a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (an::length(an::sub(a[i].t, b[i].t)) > 1e-5f || std::abs(an::qdot(a[i].r, b[i].r)) < 0.99999f) return false;
        return true;
    };
    const auto* walk = clip_named(scene.lib.clips, "Walk");
    const auto definition = an::definition_of(w, actor);
    JAGE_CHECK(walk && definition);
    if (!walk || !definition) return;
    for (int i = 1; i <= 6; ++i) {
        const float seconds = 0.05f * static_cast<float>(i);
        const an::PoseClip clips[]{{scene.lib.clip_ids[1], seconds}};
        JAGE_CHECK(an::set_pose_override(w, actor, clips, 1));
        scene.frame();
        auto expected = definition->skeleton.rest;
        an::sample(*walk, an::bind_clip(*walk, definition->skeleton), seconds, expected);
        JAGE_CHECK(an::stats().evaluated == 1 && same(an::last_pose(w, actor), expected));
    }
    scene.frame();
    an::Pose graph;
    an::evaluate(*definition, *w.get_read<an::AnimatorState>(actor), 1, false, graph);
    JAGE_CHECK(an::stats().evaluated == 1 && same(an::last_pose(w, actor), graph));
}

JAGE_TEST(lod, a_shared_pose_separates_when_a_peer_hides_or_changes_speed) {
    LodScene scene;
    auto& w = scene.world;
    an::register_clip(scene.lib.clip_ids[0], *clip_named(scene.lib.clips, "Walk"));
    const auto a = scene.actor(5), b = scene.actor(5), c = scene.actor(5);
    scene.frame();
    const auto previous = an::last_pose(w, c);
    w.get<sc::LocalToWorld>(c)->value = sc::Mat4::translation(0, 0, -5);
    w.get<an::Animator>(b)->speed = 2;
    scene.frame();
    const auto same = [](const an::Pose& x, const an::Pose& y) {
        return !x.empty() && x.size() == y.size() && std::memcmp(x.data(), y.data(), x.size() * sizeof(an::Bone)) == 0;
    };
    JAGE_CHECK(same(previous, an::last_pose(w, c)));
    JAGE_CHECK(!same(an::last_pose(w, a), an::last_pose(w, b)));
    for (auto e : {a, b}) {
        an::Pose expected;
        an::evaluate(*an::definition_of(w, e), *w.get_read<an::AnimatorState>(e), 1, false, expected);
        JAGE_CHECK(same(expected, an::last_pose(w, e)));
    }
}

JAGE_TEST(lod, a_crowd_keeps_its_skin_tier_and_reserves_the_largest_bucket_cost) {
    LodScene scene;
    auto& w = scene.world;
    float height = 0.03f;
    an::set_lod_view_source([&](ecs::World&) { return [&](an::Vec3, float) { return an::LodProjection{65, height, true}; }; });
    const auto member = [&](unsigned cost) {
        const auto e = w.create<an::CrowdMember, an::AnimationLod, sc::Transform>();
        auto& m = *w.get<an::CrowdMember>(e);
        m.clip.id = scene.lib.clip_ids[1];
        m.avatar.id = scene.lib.avatar_id;
        w.get<an::AnimationLod>(e)->cost_us = cost;
        return e;
    };
    const auto first = member(1);
    const auto second = member(0);
    const auto cost = 1 + static_cast<std::int64_t>((scene.lib.avatar.skeleton.size() + 15) / 16);
    scene.frame();
    JAGE_CHECK(an::stats().reserved_us == cost);
    w.get<an::AnimationLod>(first)->cost_us = 0;
    w.get<an::AnimationLod>(second)->cost_us = 1;
    height = 0.024f;
    scene.frame();
    JAGE_CHECK(an::stats().reserved_us == cost);
    const auto* caps = an::presented(w).skin_limits;
    JAGE_CHECK(caps && caps->contains(first.id()) && caps->at(first.id()) == 4);
}

// The takes a modifier plays in the place of others, the masks of a small graph and the parts of a graph's states: nothing of it is read on the frame's thread.
JAGE_TEST(system, what_the_parts_of_modifiers_and_states_play_is_read_ahead) {
    an::reset_system();
    const jage::test::TempDir root_dir = adventurer_project("anim-parts-ahead");
    const std::string& root = root_dir.path();
    const auto put = [&](const char* path, const std::string& text) {
        JAGE_CHECK(jage::platform::create_directories(jage::platform::join(root, "assets/moves")) && jage::platform::write_text(jage::platform::join(root, std::string("assets/") + path), text));
        { jage::assets::Database db(root); JAGE_CHECK(db.open()); db.scan(); JAGE_CHECK(db.save()); }
        jage::assets::Manifest manifest;
        JAGE_CHECK(manifest.load(jage::platform::join(root, "assets.manifest.json")));
        const jage::assets::ManifestEntry* e = manifest.find_path(path);
        JAGE_CHECK(e != nullptr);
        return e != nullptr ? e->id.value : 0;
    };
    std::map<std::string, std::string> clips;
    {
        jage::assets::Manifest manifest;
        JAGE_CHECK(manifest.load(jage::platform::join(root, "assets.manifest.json")));
        const jage::assets::ManifestEntry* model = manifest.find_path("animals/adventurer.glb");
        JAGE_CHECK(model != nullptr);
        if (model != nullptr) for (const jage::assets::SubAsset& s : model->subassets) clips[s.name] = hex(s.id.value);
    }
    const std::string walk = clips["clip:Walk"], idle = clips["clip:Idle"], attack = clips["clip:Attack"];
    JAGE_CHECK(!walk.empty() && !idle.empty() && !attack.empty());
    const auto graph = [&](const std::string& mask, const std::string& parts) {
        return R"({"format":"jage-anim-graph","name":"g","motions":[{"name":"walk","clip":")" + walk + R"("}],"layers":[{"name":"Base")" + mask + R"(,"machine":{"name":"Base","default":"Walk","states":[{"name":"Walk","motion":0)" + parts + "}]}}]}";
    };
    const std::uint64_t mask = put("moves/arm.mask.json", R"({"format":"jage-avatar-mask","name":"arm","bones":[{"bone":"upper_arm.L"}]})");
    const std::uint64_t small = put("moves/arm.animgraph.json", graph(R"(,"mask":")" + hex(mask) + "\"", ""));
    const std::uint64_t main = put("moves/figure.animgraph.json", graph("", R"(,"parts":[{"kind":"layer","clip":")" + idle + R"("}])"));
    const std::uint64_t limp = put("moves/limp.movemod.json", R"({"format":"jage-move-modifier","name":"limp","in":0,"parts":[{"kind":"layer","graph":")" + hex(small) + R"("},{"kind":"takes","replace":[{"clip":")" + walk + R"(","with":")" + attack + R"("}]}]})");
    an::bind_project(root);
    const std::uint64_t ids[] = {main, limp};
    an::read_ahead(ids, {});
    {
        ecs::World w;
        const ecs::Entity e = w.create<an::Animator, sc::Transform, sc::LocalToWorld>();
        w.get<an::Animator>(e)->graph.id = main;
        jage::core::reset_frame_load_waits();
        const jage::core::FrameThread frame("parts-ahead-test");
        for (int i = 0; i < 6; ++i) {
            if (i == 2) JAGE_CHECK(an::put_modifier(w, e, limp));
            an::tick_world(w, 1.0 / 60);
            an::tick_modifiers(w, 1.0 / 60);
            an::present_world(w, 1, 1.0f / 60);
        }
        const auto waits = jage::core::frame_load_waits();
        for (const std::string& cause : waits.causes) std::printf("    waited for %s\n", cause.c_str());
        JAGE_CHECK(waits.count == 0 && !an::last_pose(w, e).empty());
    }
    an::bind_project("");
}
