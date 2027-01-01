// Crowd groups (manual chapter 32, "Crowds"): which members share a pose, how near it lies to their own, and what a moving crowd costs the renderer.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/animation/clip.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/loop_time.hpp"
#include "jage/animation/system.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/test.hpp"
#if defined(JAGE_CROWD_RENDER_TESTS)
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/test/rhi.hpp"
#endif

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace sc = jage::scene;

namespace {
constexpr std::uint64_t kClip = 0x7c01, kAvatar = 0x7c02, kOther = 0x7c03, kMesh = 0x7c10;
constexpr std::uint32_t kPoses = 30;  // of a clip of one second at Budget::crowd_pose_rate

// A clip of one second whose one bone stands at x = the clip's fraction: a drawn pose says at which phase it was sampled.
struct Crowd {
    ecs::World world;
    std::vector<ecs::Entity> members;
    std::function<void(int)> script;  // what a game does before each frame
    int frame = 0;
    Crowd() {
        an::reset_system();
        an::Avatar avatar;
        avatar.name = "one bone";
        avatar.skeleton.names = {"root"};
        avatar.skeleton.parents = {-1};
        avatar.skeleton.rest = {an::Bone{}};
        an::ClipSource source;
        source.name = "ramp";
        source.duration = 1;
        source.root_bone = "root";
        source.settings.loop = true;
        an::BoneCurves root;
        root.bone = "root";
        root.has_t = true;
        for (int k = 0; k <= 30; ++k) for (int c = 0; c < 3; ++c) root.t[c].keys.push_back(an::CurveKey{static_cast<float>(k) / 30.0f, c == 0 ? static_cast<float>(k) / 30.0f : 0.0f, c == 0 ? 1.0f : 0.0f, c == 0 ? 1.0f : 0.0f, false});
        source.bones.push_back(root);
        an::register_avatar(kAvatar, avatar);
        an::register_clip(kClip, an::compress(source, an::Compression{}, &avatar.skeleton));
        an::register_clip(kOther, an::compress(source, an::Compression{}, &avatar.skeleton));
        for (std::uint64_t m = 0; m < 12; ++m) an::register_skin(kMesh + m, avatar.skeleton.names);
    }
    ~Crowd() { an::reset_system(); }
    void tune(ecs::Entity e, double phase, float speed) {
        an::CrowdMember& m = *world.get<an::CrowdMember>(e);
        m.clip.id = kClip;
        m.avatar.id = kAvatar;
        m.phase = an::loop_fraction(phase);
        m.speed = speed;
    }
    void add(double phase, float speed) {
        members.push_back(world.create<an::CrowdMember, sc::Transform>());
        tune(members.back(), phase, speed);
    }
    void present() {
        if (script) script(frame++);
        an::tick_world(world, 1.0 / 60);
        an::present_world(world, 1, 1.0f / 60);
    }
};
// The members' phases: spread evenly in every order, no two at the same place of a pose's span.
double phase_of(std::uint32_t i) { return std::fmod(static_cast<double>(i) * 0.6180339887498949, 1.0); }

struct Watched { std::uint32_t changes = 0, most_groups = 0; std::size_t names = 0; float furthest = 0; };
// Over `frames` frames: how often a member changed its group, the groups of a frame, the names given and the largest way from a member's phase to its pose's.
Watched watch(Crowd& crowd, int frames, std::unordered_map<std::uint64_t, std::uint64_t> last = {}) {
    Watched out;
    std::unordered_set<std::uint64_t> names;
    std::vector<sc::Mat4> bones(1);
    for (int f = 0; f < frames; ++f) {
        crowd.present();
        const an::Presented shown = an::presented(crowd.world);
        std::unordered_set<std::uint64_t> groups;
        for (const ecs::Entity e : crowd.members) {
            const auto it = shown.shares->find(e.id());
            JAGE_CHECK(it != shown.shares->end() && it->second != 0 && an::model_bones(crowd.world, e, kMesh, bones));
            if (it == shown.shares->end()) return out;
            groups.insert(it->second);
            if (const auto before = last.find(e.id()); before != last.end() && before->second != it->second) ++out.changes;
            last[e.id()] = it->second;
            const float apart = std::fabs(bones[0].m[12] - static_cast<float>(an::fraction_of(crowd.world.get_read<an::CrowdMember>(e)->phase)));
            out.furthest = std::max(out.furthest, std::min(apart, 1 - apart));
        }
        names.insert(groups.begin(), groups.end());
        out.most_groups = std::max(out.most_groups, static_cast<std::uint32_t>(groups.size()));
    }
    out.names = names.size();
    return out;
}
std::unordered_map<std::uint64_t, std::uint64_t> groups_of(const Crowd& crowd) {
    const an::Presented shown = an::presented(crowd.world);
    std::unordered_map<std::uint64_t, std::uint64_t> out;
    for (const ecs::Entity e : crowd.members) if (const auto it = shown.shares->find(e.id()); it != shown.shares->end()) out[e.id()] = it->second;
    return out;
}
std::uint32_t changed(const std::unordered_map<std::uint64_t, std::uint64_t>& before, const std::unordered_map<std::uint64_t, std::uint64_t>& now) {
    return static_cast<std::uint32_t>(std::count_if(now.begin(), now.end(), [&](const auto& row) { const auto it = before.find(row.first); return it == before.end() || it->second != row.second; }));
}
constexpr float kNear = 0.5f / static_cast<float>(kPoses) + 1e-3f;  // half a pose's span, and what the clip's reduction moves the bone by
}  // namespace

JAGE_TEST(crowd, a_member_keeps_its_group_while_its_clip_plays_on) {
    Crowd crowd;
    for (std::uint32_t i = 0; i < 100; ++i) crowd.add(phase_of(i), 1);
    const Watched seen = watch(crowd, 300);
    std::printf("    100 members, 300 frames: %u changes of group, %zu groups named, at most %u in a frame, a pose at most %.4f of the clip away\n", seen.changes, seen.names, seen.most_groups, static_cast<double>(seen.furthest));
    JAGE_CHECK(seen.changes == 0 && seen.names == seen.most_groups);
    JAGE_CHECK(seen.most_groups <= kPoses && seen.furthest <= kNear);
}

// Phases a game sets in every frame, at speed 0: one looks about, some go backwards, all at a pace of their own that changes, some jump now and then.
void walk_by_hand(Crowd& crowd, int frame) {
    const double t = frame / 60.0;
    for (std::size_t i = 0; i < crowd.members.size(); ++i) {
        const double pace = 0.5 + 0.01 * static_cast<double>(i), start = phase_of(static_cast<std::uint32_t>(i));
        double phase = start + pace * t + 0.02 * std::sin(3 * t + static_cast<double>(i));
        if (i % 5 == 4) phase = 0.5 + 0.3 * std::sin((0.7 + 0.01 * static_cast<double>(i)) * t);
        else if (i % 7 == 3) phase = start - pace * t;
        if (i % 9 == 2) phase += 0.37 * (frame / 25);
        crowd.world.get<an::CrowdMember>(crowd.members[i])->phase = an::loop_fraction(phase);
    }
}

JAGE_TEST(crowd, members_whose_phases_the_game_sets_keep_their_groups_at_any_pace) {
    Crowd crowd;
    for (std::uint32_t i = 0; i < 100; ++i) crowd.add(phase_of(i), 0);
    crowd.script = [&](int frame) { walk_by_hand(crowd, frame); };
    (void)watch(crowd, 2);  // the second frame knows how far each of them goes
    const Watched seen = watch(crowd, 600);
    std::printf("    100 members moved by hand, 600 frames: %u changes of group, %zu groups named, a pose at most %.4f of the clip away\n", seen.changes, seen.names, static_cast<double>(seen.furthest));
    JAGE_CHECK(seen.changes == 0 && seen.names == seen.most_groups && seen.most_groups <= 100 && seen.furthest <= kNear);
}

JAGE_TEST(crowd, a_crowd_of_many_speeds_parts_once_and_no_member_hops_between_groups) {
    Crowd crowd;
    constexpr std::uint32_t kMembers = 600, kFrames = 600;
    for (std::uint32_t i = 0; i < kMembers; ++i) crowd.add(phase_of(i), 0.8f + 0.4f * static_cast<float>(phase_of(i * 7 + 3)));
    (void)watch(crowd, 2);
    const Watched seen = watch(crowd, kFrames);
    std::printf("    %u members, a speed each, %u frames: %u changes of group, at most %u groups in a frame, a pose at most %.4f of the clip away\n", kMembers, kFrames, seen.changes, seen.most_groups, static_cast<double>(seen.furthest));
    JAGE_CHECK(seen.changes < kMembers / 4 && seen.most_groups <= kMembers && seen.furthest <= kNear);
}

JAGE_TEST(crowd, members_that_come_to_one_pose_and_stay_share_it_again) {
    Crowd crowd;
    constexpr double kSpan = 1.0 / kPoses, kStands = 3.5 * kSpan;
    for (int i = 0; i < 3; ++i) crowd.add(kStands, 0);
    // the first stands, the second comes and stays a tenth of a pose step from it, the third swings through both
    crowd.script = [&](int frame) {
        crowd.world.get<an::CrowdMember>(crowd.members[1])->phase = an::loop_fraction(std::max(12.8 * kSpan - 0.01 * frame, 3.6 * kSpan));
        crowd.world.get<an::CrowdMember>(crowd.members[2])->phase = an::loop_fraction(kStands + 0.01 * std::sin(0.2 * frame));
    };
    std::vector<sc::Mat4> bones(1);
    const auto shown = [&] { return an::model_bones(crowd.world, crowd.members[1], kMesh, bones) ? bones[0].m[12] : -1.0f; };
    crowd.present();
    crowd.present();
    std::uint32_t changes = 0;
    float hop = 0;
    auto before = groups_of(crowd);
    for (int f = 0; f < 400; ++f) {
        const float was = shown();
        crowd.present();
        const auto now = groups_of(crowd);
        const std::uint32_t moved = changed(before, now);
        if (moved != 0) hop = std::max(hop, std::fabs(shown() - was));
        changes += moved;
        before = now;
    }
    const std::uint64_t first = before.at(crowd.members[0].id()), second = before.at(crowd.members[1].id()), third = before.at(crowd.members[2].id());
    std::printf("    two meet and stay, one swings: %u change of group, the pose moves by %.4f of the clip with it\n", changes, static_cast<double>(hop));
    JAGE_CHECK(first == second && third != first && changes == 1 && hop <= kNear);
}

JAGE_TEST(crowd, a_member_that_jumps_leaves_its_group_and_shows_its_new_place) {
    Crowd crowd;
    for (int i = 0; i < 4; ++i) crowd.add(0.2, 1);
    (void)watch(crowd, 10);
    const auto key = [&](std::size_t i) { return an::presented(crowd.world).shares->at(crowd.members[i].id()); };
    const std::uint64_t group = key(0);
    JAGE_CHECK(key(1) == group && key(2) == group && key(3) == group && an::crowd_share_key(crowd.world, crowd.members[3]) == group);
    crowd.world.get<an::CrowdMember>(crowd.members[3])->phase += an::loop_fraction(0.5);
    std::vector<sc::Mat4> bones(1);
    const auto shown = [&](std::size_t i) { return an::model_bones(crowd.world, crowd.members[i], kMesh, bones) ? bones[0].m[12] : -1.0f; };
    // also before the next presented frame
    JAGE_CHECK(std::fabs(shown(3) - shown(0) - 0.5f) < 2 * kNear);
    const Watched seen = watch(crowd, 100);
    JAGE_CHECK(key(0) == group && key(1) == group && key(2) == group && key(3) != group && seen.changes == 0 && seen.furthest <= kNear);
    // a group nobody is left in gives its name to the next one
    crowd.world.destroy(crowd.members[3]);
    crowd.members.pop_back();
    const std::uint64_t names = watch(crowd, 2).names;
    crowd.add(0.9, 1);
    JAGE_CHECK(names == 1 && watch(crowd, 2).names == 2 && key(0) == group);
}

JAGE_TEST(crowd, a_member_that_stops_holds_its_pose_and_one_that_changes_its_clip_leaves_at_once) {
    Crowd crowd;
    for (std::uint32_t i = 0; i < 100; ++i) crowd.add(phase_of(i), 1);
    (void)watch(crowd, 20);
    std::vector<sc::Mat4> bones(1);
    const auto shown = [&](std::size_t i) { return an::model_bones(crowd.world, crowd.members[i], kMesh, bones) ? bones[0].m[12] : -1.0f; };
    // the first of its group and a later one
    const std::size_t stops[2] = {0, 70};
    const float held[2] = {shown(stops[0]), shown(stops[1])};
    auto before = groups_of(crowd);
    for (const std::size_t i : stops) crowd.world.get<an::CrowdMember>(crowd.members[i])->speed = 0;
    crowd.present();
    auto now = groups_of(crowd);
    const std::uint32_t left = changed(before, now);
    float moved = 0;
    std::uint32_t later = 0;
    for (int f = 0; f < 60; ++f) {
        for (int k = 0; k < 2; ++k) moved = std::max(moved, std::fabs(shown(stops[k]) - held[k]));
        before = now;
        crowd.present();
        now = groups_of(crowd);
        later += changed(before, now);
    }
    std::printf("    two of 100 stop: %u change their group at once, %u later, and their poses move by %.6f of the clip in 60 frames\n", left, later, static_cast<double>(moved));
    JAGE_CHECK(left == 2 && later == 0 && moved < 1e-5f);
    // another clip: the member shows it in the next frame, and the rest of its group plays on
    before = now;
    crowd.world.get<an::CrowdMember>(crowd.members[1])->clip.id = kOther;
    crowd.present();
    now = groups_of(crowd);
    const float apart = std::fabs(shown(1) - static_cast<float>(an::fraction_of(crowd.world.get_read<an::CrowdMember>(crowd.members[1])->phase)));
    std::printf("    another clip: %u change their group, the pose is %.4f of the clip away\n", changed(before, now), static_cast<double>(std::min(apart, 1 - apart)));
    JAGE_CHECK(changed(before, now) == 1 && std::min(apart, 1 - apart) <= kNear);
}

JAGE_TEST(crowd, a_member_that_plays_faster_leaves_the_others_in_their_group) {
    Crowd crowd;
    for (int i = 0; i < 4; ++i) crowd.add(0.2, 1);
    (void)watch(crowd, 10);
    const auto before = groups_of(crowd);
    crowd.world.get<an::CrowdMember>(crowd.members[0])->speed = 1.3f;
    const Watched seen = watch(crowd, 60, before);
    const auto now = groups_of(crowd);
    std::printf("    the first of four plays faster: %u changes of group, a pose at most %.4f of the clip away\n", seen.changes, static_cast<double>(seen.furthest));
    JAGE_CHECK(seen.changes == 1 && seen.furthest <= kNear && changed(before, now) == 1 && now.at(crowd.members[0].id()) != before.at(crowd.members[0].id()));
}

#if defined(JAGE_CROWD_RENDER_TESTS)
namespace rn = jage::renderer;

// Members of some meshes among a thousand standing renderers, drawn by a renderer of their own.
struct DrawnCrowd {
    std::unique_ptr<jage::rhi::Device> device;
    Crowd crowd;
    std::unique_ptr<rn::Renderer> renderer;
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> image;
    std::string error;
    std::uint32_t meshes = 0;
    bool ready = false;

    DrawnCrowd(std::uint32_t members, std::uint32_t mesh_count, float speed) : meshes(mesh_count) {
        device = jage::test::try_create_native_device("crowd-tests", true);
        if (!jage::test::require_graphics_device(device, "a moving crowd")) return;
        renderer = std::make_unique<rn::Renderer>(*device);
        ready = renderer->init(error);
        if (!ready) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ready);
        if (!ready) return;
        constexpr std::uint64_t material = 0x7c40, block = 0x7c41;
        renderer->bind_material(material, renderer->materials().default_material());
        renderer->bind_mesh(block, renderer->meshes().add_primitive("crowd/block", rn::make_cube(0.2f)));
        for (std::uint64_t m = 0; m < meshes; ++m) {
            jage::assets::MeshBlob blob;
            jage::assets::MeshPrimitive& mesh = blob.lods.emplace_back().mesh;
            mesh = rn::make_cube(0.2f + 0.02f * static_cast<float>(m));
            mesh.joints.assign(mesh.positions.size() * 4, 0);
            mesh.weights.assign(mesh.positions.size() * 4, 0.0f);
            for (std::size_t v = 0; v < mesh.positions.size(); ++v) mesh.weights[v * 4] = 1;
            const jage::assets::Mat4 bind[1] = {};
            renderer->bind_mesh(kMesh + m, renderer->meshes().add_primitive("crowd/" + std::to_string(m), mesh));
            JAGE_CHECK(renderer->bind_skin(kMesh + m, blob, bind));
        }
        ecs::World& world = crowd.world;
        const auto draws = [&](ecs::Entity e, std::uint64_t mesh, jage::schema::Vec3 at) {
            world.get<sc::Transform>(e)->position = at;
            world.get<rn::MeshRenderer>(e)->mesh.id = mesh;
            world.get<rn::MeshRenderer>(e)->material.id = material;
        };
        for (std::uint32_t i = 0; i < 1000; ++i) draws(world.create<sc::Transform, rn::MeshRenderer>(), block, {static_cast<float>(i % 50) * 0.3f - 7.5f, -2, -static_cast<float>(i / 50) * 0.3f});
        for (std::uint32_t i = 0; i < members; ++i) {
            const ecs::Entity e = world.create<an::CrowdMember, sc::Transform, rn::MeshRenderer, rn::SkinnedMesh>();
            crowd.members.push_back(e);
            crowd.tune(e, phase_of(i), speed);
            draws(e, kMesh + i % meshes, {static_cast<float>(i % 20) * 0.7f - 7, static_cast<float>(i / 20) * 0.8f - 1, 0});
        }
        const ecs::Entity camera = world.create<sc::Transform, rn::Camera>();
        world.get<sc::Transform>(camera)->position = {0, 0, 12};
        renderer->set_pose_source([](const ecs::World& w, ecs::Entity e, std::uint64_t mesh, std::span<rn::Mat4> bones) { return an::model_bones(w, e, mesh, bones); });
        renderer->set_presentation_source([](const ecs::World& w) { const an::Presented p = an::presented(w); return rn::Renderer::PresentedFrame{p.worlds, p.shares, p.skin_limits}; });
        for (int f = 0; f < 60 && renderer->skin_stats().instances == 0; ++f) frame();
    }
    void frame() {
        crowd.present();
        crowd.world.advance_tick();
        JAGE_CHECK(renderer->render_to_image(crowd.world, settings, image, error));
    }
    struct Cost { std::uint32_t changes = 0, placed = 0, rebuilds = 0, compared = 0, made = 0, skinned = 0, shared = 0; };
    Cost play(std::uint32_t frames) {
        Cost out;
        const rn::RenderStats was = renderer->stats();
        auto before = groups_of(crowd);
        for (std::uint32_t f = 0; f < frames; ++f) {
            frame();
            const auto now = groups_of(crowd);
            out.changes += changed(before, now);
            before = now;
            const rn::Renderer::SkinStats skin = renderer->skin_stats();
            out.compared += renderer->stats().cull_compared;
            out.made += skin.made;
            out.skinned += skin.instances;
            out.shared += skin.shared;
        }
        out.placed = renderer->stats().cull_placed - was.cull_placed;
        out.rebuilds = renderer->stats().cull_rebuilds - was.cull_rebuilds;
        std::printf("    %zu members of %u meshes, %u frames: %u changes of group, %u renderers placed again, %u compared, %u skinned instances made, %u whole rebuilds; %.1f groups skinned a frame\n", crowd.members.size(), meshes, frames,
                    out.changes, out.placed, out.compared, out.made, out.rebuilds, static_cast<double>(out.skinned) / frames);
        return out;
    }
};

JAGE_TEST(crowdgpu, a_moving_crowd_places_no_renderer_again) {
    DrawnCrowd scene(100, 12, 1);
    if (!scene.ready) return;
    (void)scene.play(8);
    const DrawnCrowd::Cost cost = scene.play(60);
    JAGE_CHECK(cost.skinned + cost.shared == 60 * 100);
    JAGE_CHECK(cost.changes == 0 && cost.placed == 0 && cost.compared == 0 && cost.made == 0 && cost.rebuilds == 0);
}

JAGE_TEST(crowdgpu, a_crowd_whose_phases_the_game_sets_places_no_renderer_again) {
    DrawnCrowd scene(100, 12, 0);
    if (!scene.ready) return;
    scene.crowd.script = [&](int frame) { walk_by_hand(scene.crowd, frame); };
    (void)scene.play(8);
    const DrawnCrowd::Cost cost = scene.play(60);
    JAGE_CHECK(cost.skinned + cost.shared == 60 * 100);
    JAGE_CHECK(cost.changes == 0 && cost.placed == 0 && cost.compared == 0 && cost.made == 0 && cost.rebuilds == 0);
}

// In every frame one member takes another clip: it costs its own place in the tables, and nobody else's.
JAGE_TEST(crowdgpu, a_change_of_group_takes_the_member_alone_out_of_its_place) {
    DrawnCrowd scene(100, 3, 1);
    if (!scene.ready) return;
    (void)scene.play(8);
    scene.crowd.script = [&](int frame) {
        std::uint64_t& clip = scene.crowd.world.get<an::CrowdMember>(scene.crowd.members[static_cast<std::size_t>(frame * 7 % 100)])->clip.id;
        clip = clip == kClip ? kOther : kClip;
    };
    const DrawnCrowd::Cost cost = scene.play(60);
    JAGE_CHECK(cost.skinned + cost.shared == 60 * 100 && cost.rebuilds == 0);
    JAGE_CHECK(cost.changes == 60 && cost.placed > 0 && cost.placed <= cost.changes && cost.compared <= cost.changes && cost.made <= cost.placed);
}
#endif
