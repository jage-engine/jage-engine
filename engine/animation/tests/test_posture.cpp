// How a figure holds itself: a bent trunk, a hanging arm, a hand on the body, a sway, over whatever plays.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "jage/animation/movement.hpp"
#include "jage/animation/posture.hpp"
#include "jage/animation/full_body_ik.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace js = jage::core::json;
namespace sc = jage::scene;

namespace {
constexpr double kTick = 1.0 / 60;
constexpr std::uint64_t kGraph = 0xa1, kAvatar = 0xa2, kStand = 0xa3, kPose = 0xa4;
enum Bone : std::size_t { Root, Hips, Spine, Chest, Neck, Head, LUpper, LLower, LHand, RUpper, RLower, RHand, LThigh, LShin, LFoot, RThigh, RShin, RFoot };

// A person of 1.75 m whose rest pose holds the arms out.
an::Skeleton person() {
    an::Skeleton s;
    s.names = {"root", "Hips", "Spine", "Chest", "Neck", "Head", "LeftUpperArm", "LeftLowerArm", "LeftHand", "RightUpperArm", "RightLowerArm", "RightHand",
               "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "RightUpperLeg", "RightLowerLeg", "RightFoot"};
    s.parents = {-1, 0, 1, 2, 3, 4, 3, 6, 7, 3, 9, 10, 1, 12, 13, 1, 15, 16};
    const auto at = [](float x, float y, float z = 0) { return an::Bone{{x, y, z}, {}, {1, 1, 1}}; };
    s.rest = {an::Bone{}, at(0, 0.95f), at(0, 0.12f), at(0, 0.2f), at(0, 0.2f), at(0, 0.1f), at(0.18f, 0.14f), at(0.28f, 0), at(0.26f, 0), at(-0.18f, 0.14f), at(-0.28f, 0), at(-0.26f, 0),
              at(0.1f, 0), at(0, -0.44f, 0.01f), at(0, -0.43f, -0.01f), at(-0.1f, 0), at(0, -0.44f, 0.01f), at(0, -0.43f, -0.01f)};
    return s;
}
js::Value parsed(const std::string& text) {
    js::Value v;
    js::ParseError error;
    JAGE_CHECK(js::parse(text, v, error));
    return v;
}

struct Figure {
    ecs::World world;
    ecs::Entity e;
    Figure() {
        an::reset_system();
        an::link_animation_components();
        const an::Skeleton rig = person();
        an::Avatar avatar;
        avatar.name = "person";
        avatar.skeleton = rig;
        an::register_avatar(kAvatar, avatar);
        an::ClipSource still;
        still.name = "stand";
        still.duration = 1;
        still.settings.loop = true;
        an::register_clip(kStand, an::compress(still, {}, &rig));
        an::Graph g;
        std::vector<std::string> issues;
        JAGE_CHECK(an::graph_from_json(parsed(R"({"format":"jage-anim-graph","name":"g","motions":[{"name":"stand","clip":"00000000000000a3"}],"layers":[{"name":"Base","machine":{"name":"Base","default":"Stand","states":[{"name":"Stand","motion":0}]}}]})"), g, issues));
        an::register_graph(kGraph, g);
        e = world.create<sc::Transform, an::Animator>();
        world.get<an::Animator>(e)->graph.id = kGraph;
        world.get<an::Animator>(e)->avatar.id = kAvatar;
    }
    static void hold(const std::string& parts) {
        an::MoveModifier m;
        std::vector<std::string> issues;
        JAGE_CHECK(an::modifier_from_json(parsed(R"({"format":"jage-move-modifier","name":"hold","in":0,"out":0,"parts":[)" + parts + "]}"), m, issues));
        for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
        JAGE_CHECK(std::ranges::all_of(issues, [](const std::string& i) { return i.contains("cannot hold its own"); }));
        an::register_modifier(kPose, m);
    }
    void put(float strength = 1, std::uint32_t seed = 0) { JAGE_CHECK(an::put_modifier(world, e, kPose, {.strength = strength, .seed = seed})); }
    float y = 0, z = 0;
    void tick(int ticks = 3, int frames = 1, float speed = 0) {  // metres a second
        for (int i = 0; i < ticks; ++i) {
            an::tick_world(world, kTick);
            an::tick_modifiers(world, kTick);
            for (int f = 1; f <= frames; ++f) {
                const float seconds = static_cast<float>(kTick) / static_cast<float>(frames);
                z += speed * seconds;
                world.get<sc::LocalToWorld>(e)->value = sc::Mat4::translation(0, y, z);
                an::present_world(world, static_cast<float>(f) / static_cast<float>(frames), seconds);
            }
        }
    }
    [[nodiscard]] an::Pose pose() const {
        an::Pose model;
        person().to_model(an::last_pose(world, e), model);
        return model;
    }
};
float degrees(an::Quat a, an::Quat b) {
    const float d = std::min(1.0f, std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w));
    return 2 * std::acos(d) * 57.29578f;
}
float apart(an::Vec3 a, an::Vec3 b) { return an::length(an::sub(a, b)); }
}  // namespace

JAGE_TEST(posture, the_trunk_bends_the_head_stays_level_and_the_feet_stay) {
    Figure f;
    f.tick();
    const an::Pose own = f.pose();
    Figure::hold(R"({"kind":"posture","forward":[0,20],"side":[0,-10],"head_level":1,"hips_lower":[0,0.12]})");
    f.put();
    f.tick();
    const an::Pose bent = f.pose();
    const an::Vec3 up = an::qrotate(bent[Chest].r, {0, 1, 0});
    const float forward = std::atan2(up.z, up.y) * 57.29578f, side = std::atan2(up.x, up.y) * 57.29578f;
    std::printf("    the trunk leans %.1f forward and %.1f to its left, the head turned %.2f degrees, the hips went %.0f mm down, the feet %.2f and %.2f mm away\n", static_cast<double>(forward), static_cast<double>(side),
                static_cast<double>(degrees(own[Head].r, bent[Head].r)), static_cast<double>((own[Hips].t.y - bent[Hips].t.y) * 1000), static_cast<double>(apart(own[LFoot].t, bent[LFoot].t) * 1000), static_cast<double>(apart(own[RFoot].t, bent[RFoot].t) * 1000));
    JAGE_CHECK(std::abs(forward - 20) < 1 && std::abs(side - 10) < 1 && degrees(own[Head].r, bent[Head].r) < 1.5f);
    JAGE_CHECK(std::abs(own[Hips].t.y - bent[Hips].t.y - 0.12f * 0.87f) < 0.003f && apart(own[LFoot].t, bent[LFoot].t) < 0.001f && apart(own[RFoot].t, bent[RFoot].t) < 0.001f);
    // half of it at half the strength, and nothing at none, to the bit
    JAGE_CHECK(an::set_modifier_strength(f.world, f.e, kPose, 0));
    f.tick();
    const an::Pose none = f.pose();
    JAGE_CHECK(std::memcmp(none.data(), own.data(), own.size() * sizeof(an::Bone)) == 0);
}

// Bug: the trunk bent about the way the capsule faces, so a body its take turned leaned sideways or back.
JAGE_TEST(posture, a_body_that_stands_turned_leans_its_own_way) {
    for (const float turn : {0.0f, 90.0f, 180.0f}) {
        Figure f;
        (void)f.world.set(f.e, an::CapsuleMotion{.turn = turn, .previous_turn = turn});
        Figure::hold(R"({"kind":"posture","forward":[0,20]})");
        f.put();
        f.tick();
        const an::Pose p = f.pose();
        const an::Vec3 way = an::sub(p[Neck].t, p[Hips].t), front = an::qrotate(an::qaxis_angle({0, 1, 0}, turn / 57.29578f), {0, 0, 1});
        const float ahead = an::dot(way, front) / way.y, aside = an::dot(way, {front.z, 0, -front.x}) / way.y;
        std::printf("    turned %.0f degrees: the neck is %.2f before the hips and %.2f beside them, of its height\n", static_cast<double>(turn), static_cast<double>(ahead), static_cast<double>(aside));
        JAGE_CHECK(ahead > 0.15f && std::abs(aside) < 0.01f);
    }
}

// Bug: a hanging arm kept its places in the world as the origin moved, and snapped to its rest.
JAGE_TEST(posture, a_moved_origin_leaves_a_hanging_arm_where_it_swings) {
    std::vector<an::Vec3> paths[2];
    for (const bool moves : {false, true}) {
        Figure f;
        Figure::hold(R"({"kind":"posture","hangs":"Left"})");
        const ecs::Entity origin = f.world.create<sc::SceneOrigin>();
        f.world.get<sc::SceneOrigin>(origin)->ecef = {6378137, 0, 0};
        f.put();
        f.tick(30);
        for (int i = 0; i < 40; ++i) {
            if (moves && i == 10) { f.world.get<sc::SceneOrigin>(origin)->ecef.x += 64; f.y -= 64; }
            f.tick(1, 1, 1.8f);
            const an::Pose p = f.pose();
            paths[moves ? 1 : 0].push_back(an::sub(p[LHand].t, p[LUpper].t));
        }
    }
    float most = 0;
    for (std::size_t i = 0; i < paths[0].size(); ++i) most = std::max(most, apart(paths[0][i], paths[1][i]));
    std::printf("    %.2f mm apart at most\n", static_cast<double>(most * 1000));
    JAGE_CHECK(most < 0.002f);
}

JAGE_TEST(posture, two_postures_add_up_within_the_joints_limits) {
    Figure f;
    Figure::hold(R"({"kind":"posture","forward":30},{"kind":"posture","forward":25})");
    f.put();
    f.tick();
    const auto lean = [&] { const an::Vec3 up = an::qrotate(f.pose()[Chest].r, {0, 1, 0}); return std::atan2(up.z, up.y) * 57.29578f; };
    const float both = lean();
    an::RotationLimits limits;
    for (const char* bone : {"Spine", "Chest"}) limits.joints.push_back({.bone = jage::schema::intern(bone), .axis = {0, 1, 0}, .swing = 15});
    (void)f.world.set(f.e, limits);
    f.tick();
    std::printf("    %.1f degrees, with joints of 15 degrees each %.1f\n", static_cast<double>(both), static_cast<double>(lean()));
    JAGE_CHECK(std::abs(both - 55) < 1 && std::abs(lean() - 30) < 1);
}

JAGE_TEST(posture, a_hand_lies_on_its_place_with_the_palm_to_the_body) {
    constexpr std::array places{"Belly", "Chest", "LeftSide", "RightSide", "LowerBack", "Neck", "Head", "LeftShoulder", "RightShoulder", "LeftUpperArm", "RightUpperArm", "LeftThigh", "RightThigh", "LeftKnee", "RightKnee"};
    const an::Skeleton rig = person();
    for (std::size_t arm = 0; arm < 2; ++arm) for (std::size_t p = 0; p < places.size(); ++p) {
        const auto place = static_cast<an::BodyPlace>(p);
        Figure f;
        Figure::hold(std::string(R"({"kind":"posture","forward":)") + (p >= 13 ? "80" : p >= 11 ? "50" : "5") + R"(,"hand":")" + (arm == 0 ? "Left" : "Right") + R"(","hips_lower":)" + (p >= 13 ? "0.25" : "0") + R"(,"to":")" + places[p] + "\"}");
        f.put();
        f.tick();
        const an::Pose pose = f.pose();
        std::vector<std::string> told;
        JAGE_CHECK(an::parts_from_json(parsed(std::string(R"([{"kind":"posture","hand":")") + (arm == 0 ? "Left" : "Right") + R"(","to":")" + places[p] + "\"}]"), told).size() == 1);
        an::PoseSpace space;
        space.skeleton = &rig;
        space.local = an::last_pose(f.world, f.e);
        space.build();
        const an::GaitLeg legs[] = {an::gait_leg(rig, Hips, LFoot), an::gait_leg(rig, Hips, RFoot)};
        const an::BodyRig body = an::body_rig(rig, an::FullBodyRig(rig), legs);
        an::Bone goal;
        const bool own_arm = arm == 0 ? place == an::BodyPlace::LeftUpperArm || place == an::BodyPlace::LeftShoulder : place == an::BodyPlace::RightUpperArm || place == an::BodyPlace::RightShoulder;
        JAGE_CHECK(an::place_on_body(space, body, arm, place, {}, goal) != own_arm);
        JAGE_CHECK(told.size() == (own_arm ? 1u : 0u) && (!own_arm || told[0].contains("cannot hold its own")));
        if (own_arm) continue;
        const std::size_t hand = arm == 0 ? LHand : RHand, elbow = arm == 0 ? LLower : RLower;
        const float off = apart(pose[hand].t, goal.t);
        // the palm looks down in the rest pose, whose bones are not turned
        const an::Vec3 palm = an::qrotate(pose[hand].r, {0, -1, 0}), middle = an::lerp(pose[Hips].t, pose[Chest].t, 0.6f);
        const float turned = degrees(pose[hand].r, goal.r), wide = std::hypot(pose[elbow].t.x - middle.x, pose[elbow].t.z - middle.z);
        if (off > 0.01f || turned > 1 || wide < 0.12f) std::printf("    %s hand to %s: %.0f mm off, %.0f degrees, the elbow %.0f mm from the spine\n", arm == 0 ? "left" : "right", places[p], static_cast<double>(off * 1000), static_cast<double>(turned), static_cast<double>(wide * 1000));
        JAGE_CHECK(off < 0.01f && turned < 1 && wide > 0.12f);
        if (place == an::BodyPlace::Belly || place == an::BodyPlace::Chest) JAGE_CHECK(palm.z < -0.8f);
    }
}

// The body once more, 3 cm further out and without arms, as a garment with a skin of its own that names the joints in another order.
void dress(jage::assets::Model& model, const an::Skeleton& rig, float out) {
    const an::BodySkin bare = an::skin_of_model(model, rig);
    const auto on_arm = [&](int b) {
        for (; b >= 0; b = rig.parents[static_cast<std::size_t>(b)]) if (rig.names[static_cast<std::size_t>(b)].find("Arm") != std::string::npos || rig.names[static_cast<std::size_t>(b)].find("arm") != std::string::npos) return true;
        return false;
    };
    const jage::assets::SkinData own = model.skins.front();
    const auto last = static_cast<std::uint16_t>(own.joints.size() - 1);
    jage::assets::SkinData skin = own;
    std::reverse(skin.joints.begin(), skin.joints.end());
    std::reverse(skin.inverse_bind.begin(), skin.inverse_bind.end());
    jage::assets::MeshData garment;
    garment.name = "garment";
    std::size_t first = 0;
    std::vector<jage::assets::NodeData> worn;
    for (const jage::assets::NodeData& node : model.nodes) {
        if (node.mesh < 0 || node.skin != 0) continue;
        for (jage::assets::MeshPrimitive prim : model.meshes[static_cast<std::size_t>(node.mesh)].primitives) {
            // one way out for all corners at a place, so the garment has no gaps at hard edges
            std::map<std::array<int, 3>, an::Vec3> outward;
            const auto cell = [&](std::uint32_t v) { const auto& p = prim.positions[v]; return std::array<int, 3>{static_cast<int>(std::lround(p.x * 5000)), static_cast<int>(std::lround(p.y * 5000)), static_cast<int>(std::lround(p.z * 5000))}; };
            const auto at = [&](std::uint32_t v) { const auto& p = prim.positions[v]; return an::Vec3{p.x, p.y, p.z}; };
            for (std::size_t t = 0; t + 2 < prim.indices.size(); t += 3) {
                const an::Vec3 n = an::cross(an::sub(at(prim.indices[t + 1]), at(prim.indices[t])), an::sub(at(prim.indices[t + 2]), at(prim.indices[t])));
                for (std::size_t k = 0; k < 3; ++k) { an::Vec3& sum = outward[cell(prim.indices[t + k])]; sum = an::add(sum, n); }
            }
            std::vector<jage::assets::Vec3> moved = prim.positions;
            for (std::uint32_t v = 0; v < moved.size(); ++v) if (const an::Vec3 n = outward[cell(v)]; an::length(n) > 0) { const an::Vec3 to = an::add(at(v), an::mul(an::normalize(n), out)); moved[v] = {to.x, to.y, to.z}; }
            std::vector<std::uint32_t> kept;
            for (std::size_t t = 0; t + 2 < prim.indices.size(); t += 3)
                if (!on_arm(bare.bones[first + prim.indices[t]])) kept.insert(kept.end(), {prim.indices[t], prim.indices[t + 1], prim.indices[t + 2]});
            first += prim.positions.size();
            prim.positions = std::move(moved);
            prim.indices = std::move(kept);
            for (std::uint16_t& j : prim.joints) j = static_cast<std::uint16_t>(last - j);
            for (std::uint16_t& j : prim.joints1) j = static_cast<std::uint16_t>(last - j);
            garment.primitives.push_back(std::move(prim));
        }
    }
    model.skins.push_back(std::move(skin));
    auto& node = model.nodes.emplace_back();
    node.name = "garment";
    node.skin = 1;
    node.mesh = static_cast<int>(model.meshes.size());
    model.meshes.push_back(std::move(garment));
}

// Bug: the places of the body went by the length of the legs alone, so on a body with a belly the hand sank into it by centimetres and on a slim one it hung before it.
JAGE_TEST(posture, a_palm_lies_on_the_outermost_skin_the_avatar_was_measured_on) {
    std::array<float, an::kBodyPlaces> bare{};
    for (const bool dressed : {false, true}) {
        jage::assets::Model model;
        std::string error;
        an::Skeleton rig;
        std::vector<int> joints;
        JAGE_CHECK(an::load_model_file(jage::platform::join(JAGE_ANIMATION_FIXTURES, "adventurer.glb"), model, error) && an::skeleton_from_model(model, 0, rig, joints, error));
        if (dressed) dress(model, rig, 0.03f);
        an::Avatar measured = an::auto_map(rig, *an::builtin_profile("humanoid"));
        const an::BodySkin skin = an::skin_of_model(model, rig);
        an::measure_skin(skin, measured);
        an::Avatar avatar;
        JAGE_CHECK(an::avatar_from_json(an::avatar_to_json(measured), avatar, error) && avatar.skin.size() > an::kBodyPlaces + 1);
        const an::FullBodyRig roles(rig, &avatar);
        const an::GaitLeg legs[] = {an::gait_leg(rig, roles.bones[an::FullBodyRig::Hips], roles.bones[an::FullBodyRig::LeftFoot]), an::gait_leg(rig, roles.bones[an::FullBodyRig::Hips], roles.bones[an::FullBodyRig::RightFoot])};
        const auto hand = static_cast<std::size_t>(roles.bones[an::FullBodyRig::RightHand]);
        std::vector<char> of_the_hand(rig.size(), 0);  // with its fingers, without what it carries
        for (const an::SlotBinding& s : avatar.map) if (const int b = rig.find(s.bone); b >= 0 && !s.slot.contains("Socket")) of_the_hand[static_cast<std::size_t>(b)] = 1;
        for (std::size_t b = 0; b < rig.size(); ++b) {
            int up = static_cast<int>(b);
            while (up >= 0 && up != static_cast<int>(hand)) up = rig.parents[static_cast<std::size_t>(up)];
            const auto parent = rig.parents[b];
            of_the_hand[b] = up >= 0 && (of_the_hand[b] != 0 || (b != hand && parent >= 0 && parent != static_cast<int>(hand) && of_the_hand[static_cast<std::size_t>(parent)] != 0)) ? 1 : 0;
        }
        struct Lies { float least = 1, most = -1, short_of = 0, deepest = 1; };  // metres between palm and body at five places of the palm, to its place, and of any corner of the hand
        const auto lies = [&](const an::BodyRig& body, an::BodyPlace place) {
            an::PoseSpace pose;
            pose.skeleton = &rig;
            pose.local = rig.rest;
            pose.build();
            // the arms hang as in a game, not out to the sides as in the rest pose
            for (const auto& [upper, lower] : {std::pair{body.arms[0].upper, body.arms[0].lower}, std::pair{body.arms[1].upper, body.arms[1].lower}}) {
                const an::Vec3 way = an::normalize(an::sub(pose.model[static_cast<std::size_t>(lower)].t, pose.model[static_cast<std::size_t>(upper)].t)), down = an::normalize({way.x > 0 ? 0.2f : -0.2f, -1, 0.05f});
                const auto parent = static_cast<std::size_t>(rig.parents[static_cast<std::size_t>(upper)]);
                const an::Quat q = an::qmul(an::qfrom_to(way, down), pose.model[static_cast<std::size_t>(upper)].r);
                pose.local[static_cast<std::size_t>(upper)].r = an::qnormalize(an::qmul(an::qconj(pose.model[parent].r), q));
                pose.build();
            }
            an::PostureDrawn drawn;
            drawn.trunk = {0.2f, 0, 0};
            drawn.holds[0] = {1, place, 1, {}};
            drawn.held = 1;
            std::array<an::ArmSwing, 2> swings{};
            an::draw_posture(pose, body, drawn);
            an::draw_arms(pose, body, drawn, swings, an::Bone{}, 0.02f);
            std::vector<an::Vec3> now;
            for (std::size_t c = 0; c < skin.corners.size(); ++c) {
                const auto b = static_cast<std::size_t>(std::max(0, skin.bones[c]));
                now.push_back(an::add(pose.model[b].t, an::qrotate(an::qmul(pose.model[b].r, an::qconj(body.rest[b].r)), an::sub(skin.corners[c], body.rest[b].t))));
            }
            const an::Quat palm = an::qmul(pose.model[hand].r, body.arms[1].hand_axes);
            const an::Vec3 down = an::qrotate(palm, {0, 1, 0}), along = an::qrotate(palm, {1, 0, 0}), across = an::cross(down, along);
            // the first skin of the body on a ray, or the last one of the hand; a shoulder's skin goes with its upper arm, and beside neck and head the ray begins under the chin
            const bool on_an_arm = place >= an::BodyPlace::LeftShoulder && place <= an::BodyPlace::RightUpperArm, clear = place <= an::BodyPlace::LowerBack || place >= an::BodyPlace::LeftThigh;
            const std::array<int, 2> arms{on_an_arm ? body.arms[0].lower : body.arms[0].upper, on_an_arm ? body.arms[1].lower : body.arms[1].upper};
            const float back = clear ? 0.3f : 0.1f;
            const auto meets = [&](an::Vec3 from, bool of_hand) {
                float at = of_hand ? 0.0f : 1.0f;
                for (std::size_t t = 0; t < skin.triangles.size(); t += 3) {
                    const std::array<std::size_t, 3> c{skin.triangles[t], skin.triangles[t + 1], skin.triangles[t + 2]};
                    int b = skin.bones[c[0]];
                    const bool in_hand = of_the_hand[static_cast<std::size_t>(std::max(0, b))] != 0;
                    for (; b >= 0 && b != arms[0] && b != arms[1];) b = rig.parents[static_cast<std::size_t>(b)];
                    if (of_hand ? !in_hand : b >= 0) continue;
                    const an::Vec3 a = now[c[0]], e1 = an::sub(now[c[1]], a), e2 = an::sub(now[c[2]], a), h = an::cross(down, e2);
                    const float det = an::dot(e1, h);
                    if (std::abs(det) < 1e-12f) continue;
                    const an::Vec3 s = an::sub(from, a), q = an::cross(s, e1);
                    const float u = an::dot(s, h) / det, w = an::dot(down, q) / det, far = an::dot(e2, q) / det;
                    if (u >= 0 && w >= 0 && u + w <= 1 && far > 0) at = of_hand ? std::max(at, far) : std::min(at, far);
                }
                return at;
            };
            Lies out;
            an::Bone goal;
            JAGE_CHECK(an::place_on_body(pose, body, 1, place, {}, goal));
            out.short_of = an::length(an::sub(goal.t, pose.model[hand].t));
            const an::Vec3 middle = an::add(pose.model[hand].t, an::mul(along, body.arms[1].palm));
            const float wide = 0.03f * body.leg;
            for (const an::Vec3 off : {an::Vec3{}, an::mul(along, wide), an::mul(along, -wide), an::mul(across, wide), an::mul(across, -wide)}) {
                const an::Vec3 from = an::add(middle, off);
                const float between = meets(an::sub(from, an::mul(down, back)), false) - back - meets(from, true);
                out.least = std::min(out.least, between);
                out.most = std::max(out.most, between);
            }
            for (std::size_t c = 0; c < now.size(); ++c)
                if (skin.bones[c] == static_cast<int>(hand)) out.deepest = std::min(out.deepest, meets(an::sub(now[c], an::mul(down, back)), false) - back);
            return out;
        };
        const an::BodyRig by_skin = an::body_rig(rig, roles, legs, avatar.skin), by_legs = an::body_rig(rig, roles, legs);
        for (std::size_t p = 0; p < an::kBodyPlaces; ++p) {
            const auto place = static_cast<an::BodyPlace>(p);
            if (place == an::BodyPlace::RightUpperArm || place == an::BodyPlace::RightShoulder) continue;  // no hand holds its own arm
            const Lies now = lies(by_skin, place), before = lies(by_legs, place);
            float out = 0;
            for (const an::BodyRig::Skin& s : by_skin.skin[p]) out = std::max(out, s.out[1] * 1000);
            std::printf("    %s %-13s palm %.1f to %.1f mm over the skin, by the legs alone %.1f; the arm misses it by %.0f mm, the hand's deepest corner %.1f; the skin %.0f mm out\n", dressed ? "dressed" : "bare   ", std::string(an::body_place_name(place)).c_str(),
                        static_cast<double>(now.least * 1000), static_cast<double>(now.most * 1000), static_cast<double>(before.least * 1000), static_cast<double>(now.short_of * 1000), static_cast<double>(now.deepest * 1000), static_cast<double>(out));
            const bool leg = place >= an::BodyPlace::LeftThigh, far_side = place == an::BodyPlace::LeftSide;
            if (dressed && place == an::BodyPlace::Neck) continue;  // this figure's wide head in its cloth reaches over the hand
            JAGE_CHECK(now.least > (leg || far_side ? -0.012f : -0.008f));
            if (!leg && !far_side) JAGE_CHECK(now.least < 0.008f);
            if (dressed && (leg || place <= an::BodyPlace::LowerBack)) JAGE_CHECK(out > bare[p] + 20 && out < bare[p] + 45);
            bare[p] = out;
        }
    }
}

JAGE_TEST(posture, an_arm_hangs_beside_the_hip_and_swings_alike_at_every_frame_rate) {
    std::array<std::vector<an::Vec3>, 2> paths;
    for (std::size_t rate = 0; rate < 2; ++rate) {
        Figure f;
        Figure::hold(R"({"kind":"posture","hangs":"Left"})");
        f.put();
        const int frames = rate == 0 ? 1 : 4;
        f.tick(30, frames);
        const an::Pose still = f.pose();
        const an::Vec3 arm = an::sub(still[LHand].t, still[LUpper].t);
        if (rate == 0) std::printf("    the hand hangs %.0f mm under the shoulder and %.0f mm beside it\n", static_cast<double>(-arm.y * 1000), static_cast<double>(arm.x * 1000));
        JAGE_CHECK(arm.y < -0.45f && still[LHand].t.x > 0.16f && std::abs(arm.z) < 0.12f && apart(still[RHand].t, {-0.72f, 1.41f, 0}) < 0.01f);
        // it starts off and stops: the arm stays behind, then comes past the hip and to rest
        for (int i = 0; i < 180; ++i) {
            f.tick(1, frames, i < 60 ? 1.8f : 0);
            const an::Pose p = f.pose();
            paths[rate].push_back(an::sub(p[LHand].t, p[LUpper].t));
        }
    }
    float back = 0, fore = 0, apart_most = 0;
    for (std::size_t i = 0; i < paths[0].size(); ++i) {
        if (i < 60) back = std::min(back, paths[0][i].z); else fore = std::max(fore, paths[0][i].z);
        apart_most = std::max(apart_most, apart(paths[0][i], paths[1][i]));
    }
    std::printf("    %.0f mm behind as it starts, %.0f mm ahead as it stops, %.0f mm at the end; the two rates %.1f mm apart\n", static_cast<double>(back * 1000), static_cast<double>(fore * 1000), static_cast<double>(paths[0].back().z * 1000), static_cast<double>(apart_most * 1000));
    JAGE_CHECK(back < -0.08f && fore > 0.1f && apart_most < 0.03f);
}

// Bug: the arm hung as one stiff stick, so in an even walk nothing of it moved but by the shoulder.
JAGE_TEST(posture, in_a_walk_the_forearm_swings_after_the_upper_arm) {
    const an::Skeleton rig = person();
    const an::GaitLeg legs[] = {an::gait_leg(rig, Hips, LFoot), an::gait_leg(rig, Hips, RFoot)};
    const an::BodyRig body = an::body_rig(rig, an::FullBodyRig(rig), legs);
    an::PostureDrawn drawn;
    drawn.hang[0] = 1;
    std::array<an::ArmSwing, 2> swings{};
    std::array<float, 2> least{10, 10}, most{-10, -10}, late{};
    float behind = 90, open = 0, beside = 10;
    for (int i = 0; i < 600; ++i) {
        // 1.4 m/s; the shoulders turn 6 degrees to each side in a pair of steps and rise 2 cm in each
        const float time = static_cast<float>(i) / 60, turn = 6.2831853f * time;
        an::PoseSpace pose;
        pose.skeleton = &rig;
        pose.local = rig.rest;
        pose.local[Chest].r = an::qaxis_angle({0, 1, 0}, 0.105f * std::sin(turn));
        pose.local[Hips].t.y += 0.02f * std::sin(2 * turn);
        pose.build();
        an::draw_arms(pose, body, drawn, swings, an::Bone{{0, 0, 1.4f * time}, {}, {1, 1, 1}}, 1.0f / 60);
        if (i < 300) continue;
        const auto forward = [&](std::size_t from, std::size_t to) { const an::Vec3 v = an::sub(pose.model[to].t, pose.model[from].t); return std::atan2(v.z, -v.y) * 57.29578f; };
        const std::array<float, 2> now{forward(LUpper, LLower), forward(LLower, LHand)};
        for (std::size_t k = 0; k < 2; ++k) {
            least[k] = std::min(least[k], now[k]);
            if (now[k] > most[k] && i < 360) most[k] = now[k], late[k] = time;
        }
        behind = std::min(behind, now[1] - now[0]);
        open = std::max(open, now[1] - now[0]);
        beside = std::min(beside, pose.model[LHand].t.x - pose.model[LThigh].t.x);
    }
    const float after = std::remainder(late[1] - late[0], 1.0f);
    std::printf("    the upper arm swings %.1f degrees, the forearm %.1f and %.2f s later; the elbow is bent %.1f to %.1f degrees forward; the hand stays %.0f mm outside the hip\n", static_cast<double>(most[0] - least[0]), static_cast<double>(most[1] - least[1]), static_cast<double>(after), static_cast<double>(behind), static_cast<double>(open), static_cast<double>(beside * 1000));
    JAGE_CHECK(most[1] - least[1] > 1.3f * (most[0] - least[0]) && most[1] - least[1] > 8 && after > 0.05f && after < 0.4f);
    JAGE_CHECK(behind > 2 && open - behind > 5 && beside > 0.05f);
}

JAGE_TEST(posture, a_figure_that_sways_keeps_its_feet_and_sways_alike_everywhere) {
    Figure f, other;
    Figure::hold(R"({"kind":"balance","sway":[0,4],"sway_seconds":2})");
    f.put(1, 7), other.put(1, 7);
    f.tick();
    const an::Pose first = f.pose();
    float feet = 0, hips = 0, differ = 0;
    other.tick();
    for (int i = 0; i < 240; ++i) {
        f.tick(1), other.tick(1);
        const an::Pose p = f.pose(), q = other.pose();
        feet = std::max(feet, apart(p[LFoot].t, first[LFoot].t)), hips = std::max(hips, std::abs(p[Hips].t.x));
        differ = std::max(differ, apart(p[Head].t, q[Head].t));
    }
    std::printf("    the hips go %.0f mm to a side, the feet %.2f mm\n", static_cast<double>(hips * 1000), static_cast<double>(feet * 1000));
    JAGE_CHECK(hips > 0.02f && hips < 0.08f && feet < 0.001f && differ == 0);
}
