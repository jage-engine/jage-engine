// Motion matching and critically damped spring inertialization tests (manual chapter 32, "Motion matching").
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "matching_rig.hpp"
#include "jage/animation/animator.hpp"
#include "jage/character/third_person.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/distance.hpp"
#include "jage/animation/modifiers.hpp"
#include "jage/animation/motion_matching.hpp"
#include "jage/animation/system.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace sc = jage::scene;

namespace {

constexpr double kTwoPi = 6.28318530717958647692;

an::Skeleton make_biped() {
    an::Skeleton s;
    s.names = {"root", "Hips", "Spine", "Head", "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "RightUpperLeg", "RightLowerLeg", "RightFoot"};
    s.parents = {-1, 0, 1, 2, 1, 4, 5, 1, 7, 8};
    s.rest = {
        an::Bone{},
        an::Bone{{0, 0.78f, 0}, {}, {1, 1, 1}},
        an::Bone{{0, 0.30f, 0}, {}, {1, 1, 1}},
        an::Bone{{0, 0.35f, 0}, {}, {1, 1, 1}},
        an::Bone{{-0.10f, 0, 0}, {}, {1, 1, 1}},
        an::Bone{{0, -0.44f, 0}, {}, {1, 1, 1}},
        an::Bone{{0, -0.44f, 0}, {}, {1, 1, 1}},
        an::Bone{{0.10f, 0, 0}, {}, {1, 1, 1}},
        an::Bone{{0, -0.44f, 0}, {}, {1, 1, 1}},
        an::Bone{{0, -0.44f, 0}, {}, {1, 1, 1}},
    };
    return s;
}

an::Clip make_loco_clip(const an::Skeleton& sk, std::string name, float vx, float vz, float yaw_rate_rad, bool loop, bool with_markers, float duration = 1.0f) {
    an::ClipSource src;
    src.name = std::move(name);
    src.duration = duration;
    src.sample_rate = 30.0f;
    src.root_bone = "root";
    src.settings.loop = loop;
    const int n = std::max(2, static_cast<int>(duration * 30.0f));
    const float speed = std::sqrt(vx * vx + vz * vz);
    const float stride = speed * duration * 0.5f;

    an::BoneCurves root, lu, ll, ru, rl;
    root.bone = "root"; root.has_t = true; root.has_r = true;
    lu.bone = "LeftUpperLeg"; lu.has_r = true;
    ll.bone = "LeftLowerLeg"; ll.has_r = true;
    ru.bone = "RightUpperLeg"; ru.has_r = true;
    rl.bone = "RightLowerLeg"; rl.has_r = true;

    for (int k = 0; k <= n; ++k) {
        const float u = static_cast<float>(k) / static_cast<float>(n);
        const float t = u * duration;
        const float yaw = yaw_rate_rad * t;
        const an::Quat rq = an::qaxis_angle({0, 1, 0}, yaw);
        root.t[0].keys.push_back(an::CurveKey{t, vx * t, vx, vx, false});
        root.t[1].keys.push_back(an::CurveKey{t, 0, 0, 0, false});
        root.t[2].keys.push_back(an::CurveKey{t, vz * t, vz, vz, false});
        const float rq_v[4] = {rq.x, rq.y, rq.z, rq.w};
        for (int c = 0; c < 4; ++c) root.r[c].keys.push_back(an::CurveKey{t, rq_v[c], 0, 0, false});

        // Planted leg sweeps backward during stance [0, 0.5] and forward during swing [0.5, 1.0].
        const float swing = std::min(0.45f, stride * 0.45f);
        const float phase_l = static_cast<float>(jage::core::detmath::cos(kTwoPi * static_cast<double>(u)));
        const float sl = -swing * phase_l;
        const float sr = swing * phase_l;
        const float kl = std::max(0.0f, (u >= 0.5f ? 0.35f : 0.0f) * swing);
        const float kr = std::max(0.0f, (u < 0.5f ? 0.35f : 0.0f) * swing);
        auto push_r = [](an::BoneCurves& bc, float time_s, float angle_x) {
            const an::Quat q = an::qaxis_angle({1, 0, 0}, angle_x);
            const float v[4] = {q.x, q.y, q.z, q.w};
            for (int c = 0; c < 4; ++c) bc.r[c].keys.push_back(an::CurveKey{time_s, v[c], 0, 0, false});
        };
        push_r(lu, t, sl);
        push_r(ll, t, kl);
        push_r(ru, t, sr);
        push_r(rl, t, kr);
    }
    src.bones = {root, lu, ll, ru, rl};
    if (with_markers) {
        src.markers.push_back(an::ClipMarker{0.0f, "plant.L"});
        src.markers.push_back(an::ClipMarker{duration * 0.5f, "lift.L"});
        src.markers.push_back(an::ClipMarker{duration * 0.5f, "plant.R"});
        src.markers.push_back(an::ClipMarker{duration, "lift.R"});
    }
    src.events.push_back(an::ClipEvent{duration * 0.25f, "footstep", 0, 1, "L"});
    return an::compress(src, an::Compression{}, &sk);
}

an::Clip make_upper_clip(const an::Skeleton& sk, float spine_pitch) {
    an::ClipSource src;
    src.name = "armed";
    src.duration = 1.0f;
    src.sample_rate = 30.0f;
    src.settings.loop = true;
    an::BoneCurves sp;
    sp.bone = "Spine";
    sp.has_r = true;
    const an::Quat q = an::qaxis_angle({1, 0, 0}, spine_pitch);
    const float v[4] = {q.x, q.y, q.z, q.w};
    for (int k = 0; k <= 30; ++k) {
        const float t = static_cast<float>(k) / 30.0f;
        for (int c = 0; c < 4; ++c) sp.r[c].keys.push_back(an::CurveKey{t, v[c], 0, 0, false});
    }
    src.bones = {sp};
    return an::compress(src, an::Compression{}, &sk);
}

an::PoseDatabase build_test_db(const an::Skeleton& sk, bool with_markers = true) {
    const an::Clip clips[] = {
        make_loco_clip(sk, "idle", 0.0f, 0.0f, 0.0f, true, with_markers),
        make_loco_clip(sk, "walk_f", 0.0f, 1.5f, 0.0f, true, with_markers),
        make_loco_clip(sk, "run_f", 0.0f, 4.5f, 0.0f, true, with_markers),
        make_loco_clip(sk, "run_l", -3.0f, 0.0f, 0.0f, true, with_markers),
        make_loco_clip(sk, "run_r", 3.0f, 0.0f, 0.0f, true, with_markers),
        make_loco_clip(sk, "run_b", 0.0f, -2.5f, 0.0f, true, with_markers),
        make_loco_clip(sk, "turn_l", 0.0f, 2.5f, 1.2f, true, with_markers),
        make_loco_clip(sk, "crouch_f", 0.0f, 1.0f, 0.0f, true, with_markers),
    };
    an::PoseDbDocument doc;
    doc.name = "test_db";
    doc.clips = {
        {"0000000000000001", 1u, true, 0.0f, 0.0f, 0.0f},
        {"0000000000000002", 1u, true, -0.05f, 0.0f, 0.0f},
        {"0000000000000003", 1u, true, 0.0f, 0.0f, 0.0f},
        {"0000000000000004", 1u, true, 0.0f, 0.0f, 0.0f},
        {"0000000000000005", 1u, true, 0.0f, 0.0f, 0.0f},
        {"0000000000000006", 1u, true, 0.10f, 0.0f, 0.0f},
        {"0000000000000007", 1u, true, -0.02f, 0.0f, 0.0f},
        {"0000000000000008", 2u, true, 0.0f, 0.0f, 0.0f},
    };
    const an::Clip* ptrs[] = {&clips[0], &clips[1], &clips[2], &clips[3], &clips[4], &clips[5], &clips[6], &clips[7]};
    an::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(an::build_pose_database(doc, sk, nullptr, ptrs, db, warnings, error));
    return db;
}

}  // namespace

JAGE_TEST(motion_matching, build_and_binary_roundtrip_are_deterministic_and_validate_inputs) {
    const an::Skeleton sk = make_biped();
    const an::PoseDatabase db1 = build_test_db(sk);
    const an::PoseDatabase db2 = build_test_db(sk);
    const std::vector<std::uint8_t> b1 = an::serialize_pose_database(db1);
    const std::vector<std::uint8_t> b2 = an::serialize_pose_database(db2);
    JAGE_CHECK(b1 == b2 && b1.size() > 64);

    an::PoseDatabase back;
    std::string error;
    JAGE_CHECK(an::deserialize_pose_database(b1, back, error));
    JAGE_CHECK(back.frames.size() == db1.frames.size());
    JAGE_CHECK(back.blocks.size() == db1.blocks.size());
    JAGE_CHECK(back.clip_infos.size() == db1.clip_infos.size());

    // JSON document roundtrip.
    an::PoseDbDocument doc, parsed;
    doc.name = "roundtrip";
    doc.avatar = "00000000000000ab";
    doc.tags = {"stand", "walk"};
    doc.clips.push_back({"0000000000000001", 3u, true, -0.1f, 0.05f, 0.1f});
    JAGE_CHECK(an::pose_database_from_json(an::pose_database_to_json(doc), parsed, error));
    JAGE_CHECK(parsed.name == doc.name && parsed.avatar == doc.avatar && parsed.clips.size() == 1 && parsed.clips[0].tag_mask == 3u && parsed.tags == doc.tags);

    // Invalid inputs rejected cleanly.
    an::Clip bad_clip;
    bad_clip.name = "zero";
    bad_clip.duration = 0.0f;
    const an::Clip* bad_ptrs[] = {&bad_clip};
    std::vector<std::string> warnings;
    an::PoseDatabase bad_db;
    JAGE_CHECK(!an::build_pose_database(doc, sk, nullptr, bad_ptrs, bad_db, warnings, error));

    // Zero-match tag_mask returns -1 safely without OOB.
    std::array<float, an::kFeatureDim> q{};
    an::PoseSearchParams sp;
    sp.tag_mask = 0x8000u;
    const an::PoseSearchResult none = an::search_pose_database(db1, q, sp);
    JAGE_CHECK(none.frame_index == -1 && none.clip_index == -1);

    // Without its clips no row is known to turn the root: a turn that plays does not go on.
    sp.tag_mask = 3u, sp.kind_tags = 1u, sp.asked_turn = 90, sp.current_clip = 0, sp.current_frame = 5;
    back.clips.clear();
    const an::PoseSearchResult blind = an::search_pose_database(back, q, sp), slow = an::search_pose_database_brute(back, q, sp);
    std::printf("    without its clips: frame %d of row %d\n", blind.frame_index, blind.clip_index);
    JAGE_CHECK(blind.frame_index == slow.frame_index && (blind.clip_index < 0 || (back.clip_infos[static_cast<std::size_t>(blind.clip_index)].tag_mask & 1u) == 0));
}

JAGE_TEST(motion_matching, aabb_search_matches_brute_force_with_negative_bias_and_continuing_window) {
    const an::Skeleton sk = make_biped();
    const an::PoseDatabase db = build_test_db(sk);
    jage::core::Rng rng = jage::core::Rng::stream(0x1811A0u, "animation");
    std::uint64_t total_pruned = 0, total_scanned = 0;

    for (int i = 0; i < 200; ++i) {
        const float vx = static_cast<float>(rng.uniform() * 8.0 - 4.0);
        const float vz = static_cast<float>(rng.uniform() * 8.0 - 3.0);
        const float yaw = static_cast<float>(rng.uniform() * 140.0 - 70.0);
        const an::TrajectoryPoint traj[3] = {
            {0.20f, {vx * 0.20f, vz * 0.20f}, yaw * 0.33f},
            {0.40f, {vx * 0.40f, vz * 0.40f}, yaw * 0.66f},
            {0.60f, {vx * 0.60f, vz * 0.60f}, yaw},
        };
        const std::int32_t cur_frame = (i % 5 == 0) ? -1 : static_cast<std::int32_t>(rng.next_u64() % db.frames.size());
        const std::int32_t cur_clip = cur_frame >= 0 ? static_cast<std::int32_t>(db.frames[static_cast<std::size_t>(cur_frame)].clip_index) : -1;
        std::array<float, an::kFeatureDim> q{};
        an::build_pose_query(db, cur_frame, traj, q);

        an::PoseSearchParams sp;
        sp.pose_weight = (i % 7 == 0) ? -1.0f : 1.0f;  // negative clamped cleanly to 0
        sp.trajectory_weight = 1.25f;
        sp.continuing_bias = 0.25f;
        sp.tag_mask = (i % 4 == 0) ? 2u : 1u;
        sp.current_clip = cur_clip;
        sp.current_frame = cur_frame;

        const an::PoseSearchResult fast = an::search_pose_database(db, q, sp);
        const an::PoseSearchResult ref = an::search_pose_database_brute(db, q, sp);
        JAGE_CHECK(fast.frame_index == ref.frame_index);
        JAGE_CHECK(fast.clip_index == ref.clip_index);
        JAGE_CHECK(std::fabs(fast.cost - ref.cost) < 1e-4f);
        sp.run_out = true;
        JAGE_CHECK(an::search_pose_database(db, q, sp).frame_index == an::search_pose_database_brute(db, q, sp).frame_index);
        total_pruned += fast.blocks_pruned;
        total_scanned += fast.blocks_scanned;
    }
    JAGE_CHECK(total_pruned > 0 && total_pruned >= total_scanned / 2);
}

JAGE_TEST(motion_matching, recorded_path_with_foot_lock_and_foot_placement_keeps_slide_under_bound) {
    an::reset_system();
    const an::Skeleton sk = make_biped();
    const an::PoseDatabase db = build_test_db(sk, true);
    an::register_pose_database(0x181101u, db);

    ecs::World w;
    const ecs::Entity e = w.create<sc::Transform, sc::LocalToWorld, an::Animator, an::MotionMatcher, an::CapsuleMotion, an::OrientationWarp, an::StrideWarp, an::FootLock, an::FootPlacement>();
    w.get<sc::Transform>(e)->position = {0, 0, 0};
    w.get<sc::LocalToWorld>(e)->value = sc::Mat4::identity();
    w.get<an::Animator>(e)->apply_root_motion = true;
    w.get<an::Animator>(e)->root_motion_mode = an::RootMotionMode::Expose;
    auto* mm = w.get<an::MotionMatcher>(e);
    mm->database.id = 0x181101u;
    mm->enabled = true;
    mm->search_interval = 0.05f;
    mm->tag_mask = 1u;
    w.get<an::OrientationWarp>(e)->enabled = true;
    w.get<an::StrideWarp>(e)->enabled = true;
    auto* fl = w.get<an::FootLock>(e);
    fl->enabled = true;
    fl->source = an::FootContactSource::Markers;
    fl->max_distance = 0.45f;
    auto* fp = w.get<an::FootPlacement>(e);
    fp->enabled = true;
    fp->foot_height = 0.0f;

    const int lfoot = sk.find("LeftFoot");
    const int rfoot = sk.find("RightFoot");
    bool planted_prev[2] = {false, false};
    an::Vec3 plant_anchor[2] = {};
    float max_slide = 0.0f;
    int locked_samples = 0;

        // 3-second recorded path: walk forward, angle right, turn left, decelerate to stop.
        constexpr double dt = 1.0 / 60.0;
        for (int tick = 0; tick < 180; ++tick) {
            const float t = static_cast<float>(tick) * static_cast<float>(dt);
            float vx = 0.0f, vz = 0.0f, yaw = 0.0f;
            if (t < 0.9f) { vz = 0.95f; }
            else if (t < 1.6f) { vx = 0.35f; vz = 0.90f; }
            else if (t < 2.3f) { vz = 0.95f; yaw = 20.0f; }
            else { vx = 0.0f; vz = 0.0f; }

        auto* tr = w.get<sc::Transform>(e);
        tr->position = an::add(tr->position, an::mul(an::Vec3{vx, 0, vz}, static_cast<float>(dt)));
        w.get<sc::LocalToWorld>(e)->value = sc::Mat4::translation(tr->position.x, tr->position.y, tr->position.z);
        w.get<an::CapsuleMotion>(e)->velocity = {vx, 0, vz};
        auto* m = w.get<an::MotionMatcher>(e);
        m->trajectory.clear();
        m->trajectory.push_back(an::TrajectoryPoint{0.20f, {vx * 0.20f, vz * 0.20f}, yaw * 0.33f});
        m->trajectory.push_back(an::TrajectoryPoint{0.40f, {vx * 0.40f, vz * 0.40f}, yaw * 0.66f});
        m->trajectory.push_back(an::TrajectoryPoint{0.60f, {vx * 0.60f, vz * 0.60f}, yaw});

        an::tick_world(w, dt);
        an::present_world(w, 1.0f, static_cast<float>(dt));

        const auto* st = w.get_read<an::MotionMatchState>(e);
        JAGE_CHECK(st != nullptr && st->active && st->clip_index >= 0);
        const an::Pose local = an::last_pose(w, e);
        JAGE_CHECK(local.size() == sk.size());
        an::Pose model;
        sk.to_model(local, model);
        const an::Vec3 world_p = w.get_read<sc::Transform>(e)->position;
        std::array<float, 2> contacts{};
        JAGE_CHECK(an::foot_contacts(w, e, contacts));
        const int fidx[2] = {lfoot, rfoot};
        for (int side = 0; side < 2; ++side) {
            const bool planted = (st->foot_contacts & (1u << side)) != 0;
            JAGE_CHECK((contacts[static_cast<std::size_t>(side)] > 0.5f) == planted);
            const an::Vec3 fp_world = an::add(world_p, model[static_cast<std::size_t>(fidx[side])].t);
            if (planted && planted_prev[side]) {
                const float dx = fp_world.x - plant_anchor[side].x;
                const float dz = fp_world.z - plant_anchor[side].z;
                const float slide = std::sqrt(dx * dx + dz * dz);
                max_slide = std::max(max_slide, slide);
                ++locked_samples;
            } else if (planted) {
                plant_anchor[side] = fp_world;
            }
            planted_prev[side] = planted;
        }
    }
    JAGE_CHECK(locked_samples > 40);
    JAGE_CHECK(max_slide < 0.01f);
    std::printf("motion_matching.recorded_path: max_locked_slide=%.5f m over %d planted frames\n", static_cast<double>(max_slide), locked_samples);
    an::forget_world(w);
}

JAGE_TEST(motion_matching, holden_inertialization_is_c1_continuous_overshoot_free_and_handles_stacked_jumps_and_rollback) {
    // a, b and c stand still: a cut starts at the drawn pose with its speed and decays without passing the new one
    an::Inertializer in;
    an::Pose a(2), b(2), c(2);
    a[1] = an::Bone{{0, 1, 0}, {}, {1, 1, 1}};
    b[0].r = an::qaxis_angle({0, 1, 0}, 1.0f);
    b[1] = an::Bone{{0.5f, 1, 0}, an::qaxis_angle({1, 0, 0}, 0.8f), {1, 1, 1}};
    c[0].r = an::qaxis_angle({0, 1, 0}, -0.5f);
    c[1] = an::Bone{{-0.3f, 1, 0}, an::qaxis_angle({1, 0, 0}, -0.4f), {1, 1, 1}};
    constexpr float dt = 1.0f / 60.0f;
    const auto step = [&](const an::Pose& source, const an::Pose* from = nullptr) {
        an::Pose p = source;
        if (from) {
            const an::Inertializer::Cut cut{*from, *from, *from, source, source, dt, dt};
            in.step(p, dt, 0.20f, &cut);
        } else {
            in.step(p, dt, 0.20f);
        }
        return p;
    };
    (void)step(a);
    (void)step(a);
    JAGE_CHECK(std::fabs(step(b, &a)[1].t.x) < 1e-6f);
    float x = 0, fastest = 0, before = 0;
    for (int f = 0; f < 4; ++f) {
        const float next = step(b)[1].t.x;
        JAGE_CHECK(next > x && next < 0.5f && next - x - before < 0.04f);
        before = next - x, x = next;
    }
    // a cut while the first is in flight goes on from the drawn pose, still moving towards b, and turns round without a step
    const float at_cut = step(c, &b)[1].t.x;
    JAGE_CHECK(at_cut > x && at_cut - x < before + 0.04f);
    x = at_cut;
    for (int f = 0; f < 60; ++f) {
        const float next = step(c)[1].t.x;
        fastest = std::max(fastest, std::fabs((next - x) - before));
        JAGE_CHECK(next > -0.3f - 1e-3f);
        before = next - x, x = next;
    }
    JAGE_CHECK(std::fabs(x + 0.3f) < 1e-3f && fastest < 0.05f);

    // Rollback serial collision test: same jump_serial, different clip_index must still trigger inertialization.
    an::reset_system();
    const an::Skeleton sk = make_biped();
    const an::PoseDatabase db = build_test_db(sk);
    an::register_pose_database(0x181102u, db);
    ecs::World w;
    const ecs::Entity e = w.create<sc::Transform, an::Animator, an::MotionMatcher>();
    w.get<an::MotionMatcher>(e)->database.id = 0x181102u;
    w.get<an::MotionMatcher>(e)->blend_seconds = 0.20f;
    an::tick_world(w, static_cast<double>(dt));
    an::present_world(w, 1.0f, dt);
    const an::Pose before_rb = an::last_pose(w, e);
    // Simulate rollback overwriting clip_index without advancing jump_serial.
    auto* st = w.get<an::MotionMatchState>(e);
    st->clip_index = (st->clip_index == 2) ? 3 : 2;
    st->previous_clip_index = st->clip_index;
    st->clip_time = jage::core::loop_time(0.25);
    st->previous_clip_time = st->clip_time;
    an::present_world(w, 1.0f, dt);
    const an::Pose after_rb = an::last_pose(w, e);
    // Inertializer smoothed the rollback cut (pose stays close to before_rb on frame 1).
    JAGE_CHECK(an::qangle(an::qmul(after_rb[4].r, an::qconj(before_rb[4].r))) < 0.25f);
    an::forget_world(w);
}

namespace {

constexpr std::uint64_t kLoop = 0x7d51, kGraph = 0x7d53, kAvatar = 0x7d54;

// A run at 4 m/s, a stride 0.6 s long.
an::Clip running(bool loop) {
    using namespace matching_rig;
    return take(nullptr, "run", 0.6f, loop, [](float) { return std::array<float, 2>{0, 4}; }, [](float) { return 0.0f; }, 0.7f);
}

// An avatar and a graph that plays the run.
void register_run(const an::Skeleton& rig) {
    an::reset_system();
    an::link_animation_components();
    an::register_clip(kLoop, running(true));
    an::Avatar avatar;
    avatar.name = "biped";
    avatar.skeleton = rig;
    an::register_avatar(kAvatar, avatar);
    an::Graph g;
    g.name = "run";
    char id[17];
    std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(kLoop));
    g.motions.push_back(an::Motion{"Run", id, an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    an::State state;
    state.name = "Run";
    state.path = "Base Layer.Run";
    state.motion = 0;
    an::Machine machine;
    machine.name = machine.path = "Base Layer";
    machine.states.push_back(0);
    machine.default_state = 0;
    an::Layer layer;
    layer.name = "Base Layer";
    layer.states.push_back(state);
    layer.machines.push_back(machine);
    g.layers.push_back(layer);
    an::Graph graph;
    std::vector<std::string> issues;
    (void)an::graph_from_json(an::graph_to_json(g), graph, issues);
    an::register_graph(kGraph, graph);
}

}  // namespace

// Two loops of one motion and a graph that plays it too: what is drawn across a cut is the motion, whatever the frame rate.
JAGE_TEST(motion_matching, a_cut_between_equal_motions_is_not_seen) {
    using namespace matching_rig;
    const auto rig = biped();
    constexpr std::uint64_t kLoops = 0x7d50, kOnce = 0x7d52;
    register_run(rig);
    const an::Clip clips[] = {running(true), running(true), running(false), running(true)};
    const an::Clip* ptrs[] = {&clips[0], &clips[1], &clips[2], &clips[3]};
    an::PoseDbDocument doc;
    doc.sample_rate = 60;
    // a take that ends shows its first pose again at its end, and a matcher that starts takes any phase of a loop: both are kept out
    for (const std::uint32_t tag : {1u, 2u, 4u, 8u}) doc.clips.push_back({"0000000000000001", tag, tag != 4, 0, 0, tag == 4 ? 0.15f : tag == 8 ? 0.59f : 0});
    an::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(an::build_pose_database(doc, rig, nullptr, ptrs, db, warnings, error));
    an::register_pose_database(kLoops, db);
    an::register_clip(kOnce, clips[2]);
    enum Cut { Other, Begin, Twice, ToGraph, FromGraph };
    const char* names[] = {"to another loop", "to a take's start", "twice in two ticks", "to the graph", "from the graph"};
    const int foot = rig.find("LeftFoot");
    struct Clock { int fps; double scale; };
    for (const Cut kind : {Other, Begin, Twice, ToGraph, FromGraph})
        for (const auto [fps, scale] : {Clock{30, 1}, Clock{60, 1}, Clock{144, 1}, Clock{60, 0.25}, Clock{60, 2}}) {
            ecs::World w;
            const auto e = w.create<sc::Transform, an::Animator, an::MotionMatcher>();
            auto& animator = *w.get<an::Animator>(e);
            animator.graph.id = kGraph;
            animator.avatar.id = kAvatar;
            animator.apply_root_motion = true;
            animator.root_motion_mode = an::RootMotionMode::Expose;
            // the first tick adds the states, which moves the components
            const auto mm = [&]() -> an::MotionMatcher& { return *w.get<an::MotionMatcher>(e); };
            mm().database.id = kLoops;
            mm().enabled = kind != FromGraph;
            mm().tag_mask = kind == FromGraph ? 8 : 1;
            mm().search_interval = kind == FromGraph ? 1.0f : mm().search_interval;
            mm().trajectory.push_back({0.2f, {0, 0.8f}, 0});
            // the graph starts with the first tick; the matcher is set to the same clock, a take's start to the loop's
            constexpr int kCut = 36 * 2 - 1;
            const auto same_clock = [&](std::uint64_t ticks) {
                auto& s = *w.get<an::MotionMatchState>(e);
                s.clip_time = jage::core::loop_time(static_cast<double>(ticks) / 36);
                s.previous_clip_time = jage::core::loop_time(static_cast<double>(ticks) / 36 - 1.0 / 36);
                s.search_cooldown = 1;
            };
            // the pose the motion has `seconds` in
            const auto truth = [&](double seconds) {
                an::Pose p = rig.rest, m;
                const auto at = static_cast<float>(std::fmod(seconds + 0.6, 0.6));
                an::sample(clips[0], an::bind_clip(clips[0], rig), at, p);
                p[0].t.z = 0;
                rig.to_model(p, m);
                return m[static_cast<std::size_t>(foot)].t;
            };
            int ticks = 0, moving = 0;
            std::uint32_t uncut = 0;
            float off = 0, slowest = 9;
            an::Vec3 last{};
            const int frames = static_cast<int>(3 * fps / scale);
            for (int frame = 1; frame <= frames; ++frame) {
                const double clock = static_cast<double>(frame) / fps * 60 * scale;
                for (; ticks < static_cast<int>(clock); ++ticks) {
                    if (ticks == kCut) uncut = w.get<an::MotionMatchState>(e)->jump_serial;
                    if (ticks >= kCut) mm().enabled = kind != ToGraph;
                    if ((ticks == kCut && kind != FromGraph) || (kind == Twice && ticks == kCut + 1)) mm().tag_mask = kind == Begin ? 4 : mm().tag_mask == 1 ? 2 : 1;
                    an::tick_world(w, 1.0 / 60);
                    if (ticks < kCut) {
                        if (kind != FromGraph) same_clock(static_cast<std::uint64_t>(ticks) + 1);
                    }
                }
                an::present_world(w, static_cast<float>(clock - ticks), 1.0f / static_cast<float>(fps));
                const an::Pose& pose = an::last_pose(w, e);
                an::Pose model;
                rig.to_model(pose, model);
                const an::Vec3 drawn = model[static_cast<std::size_t>(foot)].t;
                const double seconds = (clock - 1) / 60;
                if (ticks > kCut - 6 && ticks < kCut + 24) {
                    off = std::max(off, an::length(an::sub(drawn, truth(seconds))));
                    const float should = an::length(an::sub(truth(seconds), truth(seconds - scale / fps)));
                    if (should > 0.004f) ++moving, slowest = std::min(slowest, an::length(an::sub(drawn, last)) / should);
                }
                last = drawn;
            }
            std::printf("    %-18s at %3d frames a second, time scale %.2f: %u cuts, the foot leaves its motion by %.5f m, the slowest of %d frames goes %.3f of its way\n", names[kind], fps, scale,
                        w.get<an::MotionMatchState>(e)->jump_serial - uncut, static_cast<double>(off), moving, static_cast<double>(slowest));
            // before its start a take goes on as it starts, so only what its motion bends anew in a tick stays
            JAGE_CHECK(off < (kind == Begin ? 0.01f : 0.002f) && slowest > 0.8f && moving > 10 && w.get<an::MotionMatchState>(e)->jump_serial > uncut);
            an::forget_world(w);
        }
}

// The body lies in the very pose the clip has and stands still: it takes on the clip's speed instead of jumping to it.
JAGE_TEST(motion_matching, a_get_up_starts_at_rest_and_takes_on_the_clips_speed) {
    const auto rig = matching_rig::biped();
    register_run(rig);
    ecs::World worlds[2];
    ecs::Entity bodies[2];
    for (std::size_t i = 0; i < 2; ++i) {
        bodies[i] = worlds[i].create<sc::Transform, an::Animator, an::PhysicalAnimation>();
        auto& animator = *worlds[i].get<an::Animator>(bodies[i]);
        animator.graph.id = kGraph;
        animator.avatar.id = kAvatar;
        animator.apply_root_motion = true;
        animator.root_motion_mode = an::RootMotionMode::Expose;
    }
    const auto foot = static_cast<std::size_t>(rig.find("LeftFoot"));
    std::array<an::Vec3, 2> last{};
    std::array<float, 2> way{};  // of the foot in the frame: the clip alone, the body that rises
    const auto frame = [&] {
        for (std::size_t i = 0; i < 2; ++i) {
            an::tick_world(worlds[i], 1.0 / 60);
            an::present_world(worlds[i], 1, 1.0f / 60);
            an::Pose model;
            rig.to_model(an::last_pose(worlds[i], bodies[i]), model);
            way[i] = an::length(an::sub(model[foot].t, last[i]));
            last[i] = model[foot].t;
        }
    };
    for (int i = 0; i < 30; ++i) frame();
    const float usual = way[0];
    an::Pose lying;
    rig.to_model(an::last_pose(worlds[1], bodies[1]), lying);
    worlds[1].get<an::PhysicalAnimation>(bodies[1])->rising = true;
    an::capture_get_up(worlds[1], bodies[1], lying);
    float before = 0, change = 0;
    for (int i = 0; i < 6; ++i) {
        frame();
        change = std::max(change, std::fabs(way[1] - before));
        before = way[1];
    }
    for (int i = 0; i < 90; ++i) frame();
    const float left = an::length(an::sub(last[0], last[1]));
    std::printf("    the clip moves the foot by %.4f m a frame; the way of the first frames changes by at most %.4f m, and %.4f m are left after 1.6 s\n", static_cast<double>(usual), static_cast<double>(change), static_cast<double>(left));
    JAGE_CHECK(usual > 0.03f && change < 0.35f * usual && left < 0.01f);
    for (auto& w : worlds) an::forget_world(w);
}

JAGE_TEST(motion_matching, synced_upper_layers_standalone_mode_step_animator_and_world_hash_invariance) {
    an::reset_system();
    const an::Skeleton sk = make_biped();
    const an::PoseDatabase db = build_test_db(sk);
    const an::Clip idle = make_loco_clip(sk, "idle", 0, 0, 0, true, true);
    const an::Clip upper = make_upper_clip(sk, 0.45f);
    an::register_pose_database(0x181103u, db);
    an::register_clip(0x101u, idle);
    an::register_clip(0x102u, upper);

    // Build a 2-layer graph where layer 1 ("Armed") is synced to layer 0 (the topology of a large-world game's player).
    an::Graph g;
    g.name = "mm_with_armed";
    g.motions.push_back(an::Motion{"Idle", "0000000000000101", an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    g.motions.push_back(an::Motion{"ArmedIdle", "0000000000000102", an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    an::Layer l0, l1;
    l0.name = "Base Layer";
    an::Machine m0; m0.name = l0.name; m0.path = l0.name;
    an::State st0; st0.name = "Idle"; st0.path = "Base Layer.Idle"; st0.motion = 0;
    l0.states = {st0}; m0.states = {0}; m0.default_state = 0; l0.machines = {m0};
    l1.name = "Armed"; l1.weight = 1.0f; l1.blending = an::LayerBlending::Override; l1.synced_layer = 0; l1.synced_motions = {1};
    g.layers = {l0, l1};
    an::register_graph(0x201u, g);

    an::Avatar av;
    av.name = "biped"; av.profile = "humanoid"; av.skeleton = sk;
    an::register_avatar(0x301u, av);

    // World A (headless, never presented) vs World B (presented every tick): world hash must stay identical.
    auto setup_world = [&](ecs::World& w) -> ecs::Entity {
        const ecs::Entity e = w.create<sc::Transform, an::Animator, an::MotionMatcher>();
        w.get<an::Animator>(e)->graph.id = 0x201u;
        w.get<an::Animator>(e)->avatar.id = 0x301u;
        auto* mm = w.get<an::MotionMatcher>(e);
        mm->database.id = 0x181103u;
        mm->enabled = true;
        mm->trajectory.push_back(an::TrajectoryPoint{0.2f, {0, 0.9f}, 0});
        mm->trajectory.push_back(an::TrajectoryPoint{0.4f, {0, 1.8f}, 0});
        mm->trajectory.push_back(an::TrajectoryPoint{0.6f, {0, 2.7f}, 0});
        return e;
    };

    ecs::World wa, wb;
    (void)setup_world(wa);
    const ecs::Entity eb = setup_world(wb);
    for (int t = 0; t < 15; ++t) {
        an::tick_world(wa, 1.0 / 60.0);
        an::tick_world(wb, 1.0 / 60.0);
        an::present_world(wb, 1.0f, 1.0f / 60.0f);
    }
    JAGE_CHECK(ecs::world_hash(wa) == ecs::world_hash(wb));

    // Verify Armed synced layer (spine pitch ~0.45 rad) composed on top of Motion Matching layer 0!
    const an::Pose posed = an::last_pose(wb, eb);
    const an::Quat want_spine = an::qaxis_angle({1, 0, 0}, 0.45f);
    JAGE_CHECK(an::qangle(an::qmul(posed[2].r, an::qconj(want_spine))) < 0.05f);

    // Verify clean handoff MotionMatcher -> Graph -> MotionMatcher and step_animator parity.
    wb.get<an::MotionMatcher>(eb)->enabled = false;
    JAGE_CHECK(an::step_animator(wb, eb, 1.0 / 60.0));
    JAGE_CHECK(!wb.get_read<an::MotionMatchState>(eb)->active);
    an::present_world(wb, 1.0f, 1.0f / 60.0f);

    // Re-enter MotionMatcher: clip_index resets cleanly and picks a valid clip.
    wb.get<an::MotionMatcher>(eb)->enabled = true;
    JAGE_CHECK(an::step_animator(wb, eb, 1.0 / 60.0));
    JAGE_CHECK(wb.get_read<an::MotionMatchState>(eb)->active && wb.get_read<an::MotionMatchState>(eb)->clip_index >= 0);

    // Standalone MotionMatcher with graph == 0 works with zero graph.
    ecs::World ws;
    const ecs::Entity es = ws.create<sc::Transform, an::Animator, an::MotionMatcher>();
    ws.get<an::MotionMatcher>(es)->database.id = 0x181103u;
    ws.get<an::MotionMatcher>(es)->tag_mask = 2u;  // crouch_f (clip 7)
    an::tick_world(ws, 1.0 / 60.0);
    an::present_world(ws, 1.0f, 1.0f / 60.0f);
    JAGE_CHECK(ws.get_read<an::MotionMatchState>(es)->clip_index == 7);
    JAGE_CHECK(an::last_pose(ws, es).size() == sk.size());

    an::forget_world(wa);
    an::forget_world(wb);
    an::forget_world(ws);
}

// Speeds ahead by time, their change held to what a motor does: each tick shows the way ahead and yields the take.
struct Straight {
    ecs::World world;
    ecs::Entity e;
    float speed = 0;
    explicit Straight(float start_end = 0) {
        matching_rig::register_assets(start_end);
        e = world.create<sc::Transform, an::Animator, an::MotionMatcher>();
        auto& mm = *world.get<an::MotionMatcher>(e);
        mm.database.id = matching_rig::kDatabase;
        mm.tag_mask = matching_rig::kGround;
    }
    ~Straight() { an::forget_world(world); }
    std::int32_t run(float wish) {
        auto& path = world.get<an::MotionMatcher>(e)->trajectory;
        const auto nearer = [wish](float v) { return v + std::clamp(wish - v, -16.0f / 60, 16.0f / 60); };
        speed = nearer(speed);
        path.clear();
        float v = speed, way = 0;
        int k = 0;
        for (const float at : matching_rig::kHorizons) {
            for (; k < static_cast<int>(std::lround(at * 60)); ++k) v = nearer(v), way += v / 60;
            path.push_back({at, {0, way}, 0});
        }
        an::tick_world(world, 1.0 / 60);
        return state().clip_index;
    }
    const an::MotionMatchState& state() { return *world.get_read<an::MotionMatchState>(e); }
};

JAGE_TEST(motion_matching, a_take_that_ran_out_gives_way_to_the_loop_that_goes_on) {
    for (const float start_end : {0.0f, 0.6f}) {
        Straight c(start_end);
        std::vector<std::int32_t> takes;
        std::vector<int> ticks;
        for (int tick = 0; tick < 480; ++tick) {
            const auto take = c.run(tick >= 60 && tick < 270 ? 4.0f : 0.0f);
            if (takes.empty() || takes.back() != take) takes.push_back(take), ticks.push_back(0);
            ++ticks.back();
        }
        std::printf("    the start leaves out %.1f s:", static_cast<double>(start_end));
        for (std::size_t i = 0; i < takes.size(); ++i) std::printf(" take %d for %d ticks", takes[i], ticks[i]);
        std::printf("\n");
        using namespace matching_rig;
        JAGE_CHECK(takes == (std::vector<std::int32_t>{Idle, Start, Run, Stop, Idle}));
        // the start plays to its end or its excluded end and one search on, the stop to its end
        const int start = static_cast<int>(std::lround((1 - start_end) * 60)), search = static_cast<int>(std::ceil(an::MotionMatcher{}.search_interval * 60)) + 1;
        JAGE_CHECK(ticks.size() == 5 && ticks[1] <= start + search && ticks[3] <= 61);
    }
}

JAGE_TEST(motion_matching, an_ended_take_holds_its_last_pose_while_no_loop_fits_its_path) {
    const auto db = matching_rig::database();
    const auto& stop = db.clip_infos[matching_rig::Stop];
    const std::int32_t last = static_cast<std::int32_t>(stop.first_frame + stop.frame_count) - 1;
    const auto after = [&](float speed, bool loops) {
        auto own = db;
        for (std::int32_t i = 0; i < matching_rig::Takes; ++i) if (own.clip_infos[static_cast<std::size_t>(i)].loop && !loops) own.clip_infos[static_cast<std::size_t>(i)].tag_mask = 0;
        const an::TrajectoryPoint path[] = {{0.2f, {0, speed * 0.2f}, 0}, {0.5f, {0, speed * 0.5f}, 0}, {1, {0, speed}, 0}};
        std::array<float, an::kFeatureDim> query{};
        an::build_pose_query(own, last, path, query);
        an::PoseSearchParams params;
        params.tag_mask = matching_rig::kGround;
        params.current_clip = matching_rig::Stop;
        params.current_frame = last;
        params.run_out = true;
        return an::search_pose_database(own, query, params);
    };
    JAGE_CHECK(after(0, true).clip_index == matching_rig::Idle && after(4, true).clip_index == matching_rig::Run);
    const auto held = after(0, false);
    JAGE_CHECK(held.clip_index == matching_rig::Stop && std::abs(held.frame_index - last) <= 2);
}

// A fall longer than its take holds the last pose; the ground's tags bring the landing by its pose, not the loop whose path fits as well.
JAGE_TEST(motion_matching, a_landing_take_follows_a_fall_that_ran_out) {
    using namespace matching_rig;
    constexpr std::uint64_t kFalls = 0x7d61;
    const auto still = [](float) { return std::array<float, 2>{0, 0}; };
    const auto ahead = [](float) { return 0.0f; };
    // the landing begins in the pose the fall ends in
    const an::Clip clips[] = {take(nullptr, "idle", 1, true, still, ahead), take(nullptr, "fall", 0.5f, false, still, ahead, 0.7f), take(nullptr, "land", 0.5f, false, still, ahead, 0.7f)};
    const an::Clip* ptrs[] = {&clips[0], &clips[1], &clips[2]};
    enum { Stands, Falls, Lands };
    an::PoseDbDocument doc;
    doc.clips = {{"0000000000000001", kGround, true}, {"0000000000000001", kAir, false}, {"0000000000000001", kGround, false}};
    an::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(an::build_pose_database(doc, biped(), nullptr, ptrs, db, warnings, error));
    an::reset_system();
    an::link_animation_components();
    an::register_pose_database(kFalls, db);
    for (const int fall : {15, 60}) {
        ecs::World w;
        const auto e = w.create<sc::Transform, an::Animator, an::MotionMatcher>();
        w.get<an::MotionMatcher>(e)->database.id = kFalls;
        w.get<an::MotionMatcher>(e)->tag_mask = kAir;
        const auto after = [&](int ticks) {
            for (int i = 0; i < ticks; ++i) an::tick_world(w, 1.0 / 60);
            return w.get<an::MotionMatchState>(e)->clip_index;
        };
        JAGE_CHECK(after(fall) == Falls);
        w.get<an::MotionMatcher>(e)->tag_mask = kGround;
        const std::int32_t next = after(1), then = after(60);
        std::printf("    a fall of %.2f s: take %d follows, then %d\n", fall / 60.0, next, then);
        JAGE_CHECK(next == Lands && then == Stands);
        an::forget_world(w);
    }
    // tags of the playing take alone let it go on and choose no other of its kind
    for (const std::int32_t from : {static_cast<std::int32_t>(Stands), static_cast<std::int32_t>(Falls)}) {
        an::PoseSearchParams params;
        params.tag_mask = kGround;
        params.playing_tags = kAir;
        params.current_clip = from;
        params.current_frame = static_cast<std::int32_t>(db.clip_infos[static_cast<std::size_t>(from)].first_frame) + 10;
        std::array<float, an::kFeatureDim> query = db.frames[static_cast<std::size_t>(db.clip_infos[Falls].first_frame) + 10].features;
        const auto fast = an::search_pose_database(db, query, params), brute = an::search_pose_database_brute(db, query, params);
        JAGE_CHECK(fast.frame_index == brute.frame_index && (fast.clip_index == Falls) == (from == Falls));
    }
}

// Rows of a kind, as a start is one, need their kind and one of their other tags; the wrong ones cost nothing here.
JAGE_TEST(motion_matching, a_row_of_a_kind_is_chosen_by_its_kind_and_one_of_its_other_tags) {
    using namespace matching_rig;
    constexpr std::uint32_t kWalks = 1, kRuns = 2, kStarts = 16, kStops = 32;
    enum { WalkLoop, RunLoop, WalkStart, RunStart, AnyStop, Rows };
    auto db = database();
    const std::uint32_t tags[] = {kWalks, kRuns, kWalks | kStarts, kRuns | kStarts, kStops};
    const std::int32_t takes[] = {Walk, Run, Sprint, Start, Stop};
    const auto row_of = [&](std::int32_t clip) { return static_cast<int>(std::find(std::begin(takes), std::end(takes), clip) - std::begin(takes)); };
    for (std::size_t i = 0; i < db.clip_infos.size(); ++i) {
        const int row = row_of(static_cast<std::int32_t>(i));
        db.clip_infos[i].tag_mask = row < Rows ? tags[row] : 0;
    }
    for (auto& block : db.blocks) block.tag_mask_union = db.clip_infos[db.frames[block.first_frame].clip_index].tag_mask;
    struct Case { std::uint32_t asked, kinds; bool only; std::uint32_t may; };
    const auto bit = [](int row) { return 1u << row; };
    for (const Case& k : {Case{kRuns, kStarts | kStops, false, bit(RunLoop)}, Case{kRuns | kStarts, kStarts | kStops, false, bit(RunLoop) | bit(RunStart)},
                          Case{kRuns | kStarts, kStarts | kStops, true, bit(RunStart)}, Case{kRuns | kStops, kStarts | kStops, true, bit(AnyStop)},
                          Case{kStarts, kStarts | kStops, true, 0}, Case{kWalks, kStarts, true, bit(WalkLoop)},
                          Case{kRuns | kStarts, 0, false, bit(RunLoop) | bit(WalkStart) | bit(RunStart)}}) {
        std::uint32_t found = 0;
        for (int row = 0; row < Rows; ++row) {
            an::PoseSearchParams params;
            params.tag_mask = k.asked, params.kind_tags = k.kinds, params.kinds_only = k.only;
            const auto& query = db.frames[db.clip_infos[static_cast<std::size_t>(takes[row])].first_frame + 5].features;
            const auto fast = an::search_pose_database(db, query, params), brute = an::search_pose_database_brute(db, query, params);
            JAGE_CHECK(fast.frame_index == brute.frame_index);
            if (fast.clip_index >= 0) found |= bit(row_of(fast.clip_index));
        }
        std::printf("    asked %02x of kinds %02x%s: rows %02x\n", k.asked, k.kinds, k.only ? " alone" : "", found);
        JAGE_CHECK(found == k.may);
    }
    // a path to the side: no row of the kind goes that way, so the others stay in
    an::PoseSearchParams params;
    params.tag_mask = kRuns | kStarts, params.kind_tags = kStarts, params.kinds_only = true;
    const auto& aside = db.frames[db.clip_infos[Left].first_frame + 10].features;
    const auto alone = an::search_pose_database(db, aside, params), brute = an::search_pose_database_brute(db, aside, params);
    params.tag_mask = kRuns, params.kinds_only = false;
    JAGE_CHECK(alone.frame_index >= 0 && alone.frame_index == an::search_pose_database(db, aside, params).frame_index && alone.frame_index == brute.frame_index);
}

// A steady turn asks for the same path at every moment, while each step of a take turns a little faster and slower.
JAGE_TEST(motion_matching, a_row_may_keep_a_search_out_of_the_take_that_plays) {
    using namespace matching_rig;
    constexpr float kRad = 0.01745329252f, kSpeed = 3, kRate = 90;
    constexpr std::uint64_t kTurns = 0x7d60;
    const auto facing = [](float t) { return kRate * t + 60 * (1 - std::cos(6.2831853f * t)) / 6.2831853f; };
    const an::Clip turn = take(nullptr, "turn", 4, false, [&](float t) { return std::array<float, 2>{kSpeed * std::sin(facing(t) * kRad), kSpeed * std::cos(facing(t) * kRad)}; }, facing);
    const an::Clip run = take(nullptr, "run", 1, true, [](float) { return std::array<float, 2>{0, kSpeed}; }, [](float) { return 0.0f; });
    const an::Clip* clips[] = {&turn, &run};
    struct Case { const char* name; bool loop, flag; float bias, exclude; };
    for (const Case& k : {Case{"today's rules", false, false, -1, 0}, Case{"no_reselection", false, true, -1, 0}, Case{"its own bias", false, false, 15, 0}, Case{"a loop with it", true, true, -1, 0.3f}}) {
        an::reset_system();
        an::link_animation_components();
        an::PoseDbDocument doc;
        doc.horizons = kHorizons;
        doc.clips.push_back({"0000000000000001", 1, k.loop, 0, k.exclude, k.exclude, k.flag, k.bias});
        doc.clips.push_back({"0000000000000001", 1, true, 0, 0, 0});
        an::PoseDbDocument read;
        an::PoseDatabase built, db;
        std::vector<std::string> warnings;
        std::string error;
        JAGE_CHECK(an::pose_database_from_json(an::pose_database_to_json(doc), read, error));
        JAGE_CHECK(an::build_pose_database(read, biped(), nullptr, clips, built, warnings, error));
        JAGE_CHECK(an::deserialize_pose_database(an::serialize_pose_database(built), db, error));
        JAGE_CHECK(db.clip_infos[0].no_reselection == k.flag && db.clip_infos[0].continuing_bias == k.bias && !db.clip_infos[1].no_reselection);
        built.clip_infos = db.clip_infos;
        an::register_pose_database(kTurns, built);
        ecs::World w;
        const auto e = w.create<sc::Transform, an::Animator, an::MotionMatcher>();
        auto& mm = *w.get<an::MotionMatcher>(e);
        mm.database.id = kTurns;
        for (const float at : kHorizons) {
            const float a = kRate * at * kRad, radius = kSpeed / (kRate * kRad);
            mm.trajectory.push_back({at, {radius * (1 - std::cos(a)), radius * std::sin(a)}, kRate * at});
        }
        int back = 0, again = 0, turning = 0;
        an::MotionMatchState before{};
        for (int tick = 0; tick < 600; ++tick) {
            an::tick_world(w, 1.0 / 60);
            const auto now = *w.get_read<an::MotionMatchState>(e);
            if (tick > 0 && now.jump_serial != before.jump_serial && now.clip_index == before.clip_index)
                ++(!k.loop && jage::core::normalized(before.clip_time) * 4 + 1.5 / 60 > 4 ? again : back);
            turning += now.clip_index == 0 ? 1 : 0;
            before = now;
        }
        std::printf("    %-15s in 10 s of a steady turn: %d ticks in the turning take, %d cuts back into it, begun again after its end %d times\n", k.name, turning, back, again);
        JAGE_CHECK(turning == 600);
        if (!k.flag && k.bias < 0) JAGE_CHECK(back > 60);
        else if (!k.flag) JAGE_CHECK(back < 30);
        else JAGE_CHECK(back == 0 && (k.loop ? before.clip_time.loops >= 2 : again >= 2));
        an::forget_world(w);
    }
}

JAGE_TEST(motion_matching, the_rules_of_a_row_end_with_its_take) {
    const an::PoseDatabase db = build_test_db(make_biped());
    an::PoseDatabase same = db, own = db;
    for (auto& ci : same.clip_infos) ci.continuing_bias = 0.25f;
    for (auto& ci : own.clip_infos) ci.no_reselection = true, ci.continuing_bias = 6;
    jage::core::Rng rng = jage::core::Rng::stream(0x1811A2u, "animation");
    const auto equal = [](const an::PoseSearchResult& a, const an::PoseSearchResult& b) { return a.frame_index == b.frame_index && std::bit_cast<std::uint32_t>(a.cost) == std::bit_cast<std::uint32_t>(b.cost); };
    int held = 0, left = 0;
    for (int i = 0; i < 200; ++i) {
        const float vx = static_cast<float>(rng.uniform() * 8.0 - 4.0), vz = static_cast<float>(rng.uniform() * 8.0 - 3.0);
        const an::TrajectoryPoint path[] = {{0.2f, {vx * 0.2f, vz * 0.2f}, 0}, {0.4f, {vx * 0.4f, vz * 0.4f}, 0}, {0.6f, {vx * 0.6f, vz * 0.6f}, 0}};
        an::PoseSearchParams sp;
        sp.continuing_bias = 0.25f;
        sp.current_frame = static_cast<std::int32_t>(rng.next_u64() % db.frames.size());
        sp.current_clip = db.frames[static_cast<std::size_t>(sp.current_frame)].clip_index;
        std::array<float, an::kFeatureDim> q{};
        an::build_pose_query(db, sp.current_frame, path, q);
        JAGE_CHECK(equal(an::search_pose_database(db, q, sp), an::search_pose_database(same, q, sp)));
        const auto r = an::search_pose_database(own, q, sp);
        JAGE_CHECK(equal(r, an::search_pose_database_brute(own, q, sp)));
        JAGE_CHECK(r.clip_index != sp.current_clip || std::abs(r.frame_index - sp.current_frame) <= 2);
        ++(r.clip_index == sp.current_clip ? held : left);
        sp.run_out = true;
        JAGE_CHECK(equal(an::search_pose_database(own, q, sp), an::search_pose_database(db, q, sp)));
    }
    std::printf("    %d of 200 searches play on, %d go to another take\n", held, left);
    JAGE_CHECK(held > 20 && left > 20);
}

// A loop's first and last frame are frames like the others: no channel steps further there than inside the loop.
JAGE_TEST(motion_matching, a_loops_seam_frames_carry_the_speeds_of_their_neighbours) {
    const auto rig = matching_rig::biped();
    struct Case { const char* name; float speed, turn; };
    for (const Case& k : {Case{"ahead", 4, 0}, Case{"an arc", 3, 90}, Case{"on the spot", 0, 120}})
        for (const float rate : {30.0f, 60.0f})
            for (const float duration : {1.0f, 0.75f}) {
                const float turn = k.turn * 0.01745329252f;
                const an::Clip clip = matching_rig::take(nullptr, "loop", duration, true, [&](float t) { return std::array<float, 2>{k.speed * std::sin(turn * t), k.speed * std::cos(turn * t)}; },
                                                         [&](float t) { return k.turn * t; }, 0.5f);
                an::PoseDbDocument doc;
                doc.sample_rate = rate;
                doc.clips.push_back({"0000000000000001", 1u, true, 0, 0, 0});
                const an::Clip* clips[] = {&clip};
                an::PoseDatabase db;
                std::vector<std::string> warnings;
                std::string error;
                JAGE_CHECK(an::build_pose_database(doc, rig, nullptr, clips, db, warnings, error));
                const std::size_t n = db.frames.size();
                float inside = 0, seam = 0;
                std::uint32_t worst = 0;
                for (std::uint32_t c = 0; c < an::kFeatureDim; ++c) {
                    const auto step = [&](std::size_t f) { return std::abs(db.frames[(f + 1) % n].features[c] - db.frames[f].features[c]) / (db.sqrt_weight[c] * db.inv_std[c]); };
                    float in = 0, at = std::max(step(0), std::max(step(n - 2), step(n - 1)));
                    for (std::size_t f = 1; f + 2 < n; ++f) in = std::max(in, step(f));
                    if (at - in > seam - inside) seam = at, inside = in, worst = c;
                    JAGE_CHECK(at <= 1.1f * in + 0.02f);
                }
                std::printf("    %-11s %.0f Hz, %.2f s: channel %u steps by %.3f at the seam, by %.3f inside\n", k.name, static_cast<double>(rate), static_cast<double>(duration), worst,
                            static_cast<double>(seam), static_cast<double>(inside));
            }
}

JAGE_TEST(motion_matching, a_third_person_trajectory_selects_a_pose_without_a_graph) {
    an::reset_system();
    const auto sk = make_biped();
    an::register_pose_database(0x181104u, build_test_db(sk, true));
    ecs::World world;
    const auto e = world.create<sc::Transform, an::Animator, an::MotionMatcher>();
    auto& mm = *world.get<an::MotionMatcher>(e);
    mm.database.id = 0x181104u;
    jage::character::ThirdPerson body;
    body.velocity = {0, 0, 2};
    body.movement_tags = 1;
    body.crouch_tags = 2;
    body.crouched = true;
    jage::character::GraphParameters cache;
    jage::character::drive_animation(world, e, body, 1.0f / 60, cache);
    JAGE_CHECK(mm.trajectory.size() == 3 && std::abs(mm.trajectory[2].position.y - 1.2f) < 0.001f);
    an::tick_world(world, 1.0 / 60.0);
    an::present_world(world, 1.0f, 1.0f / 60.0f);
    const auto* match = world.get_read<an::MotionMatchState>(e);
    JAGE_CHECK(match && match->active && match->clip_index == 7);
    body.crouched = false;
    jage::character::drive_animation(world, e, body, 1.0f / 60, cache);
    JAGE_CHECK(world.get_read<an::MotionMatcher>(e)->tag_mask == 1);
    body.match_trajectory = false;
    auto& own = world.get<an::MotionMatcher>(e)->trajectory;
    own.clear();
    own.push_back({0.5f, {0.3f, 0.7f}, 25});
    jage::character::drive_animation(world, e, body, 1.0f / 60, cache);
    const auto& kept = world.get_read<an::MotionMatcher>(e)->trajectory;
    JAGE_CHECK(kept.size() == 1 && kept[0].time == 0.5f && kept[0].position.x == 0.3f && kept[0].facing_deg == 25);
    JAGE_CHECK(an::last_pose(world, e).size() == sk.size());
    an::forget_world(world);
}

// Rigs of some tools rest their root bone turned, a biped of 3ds Max by a quarter: their clips travel, turn and match as those of an even root.
JAGE_TEST(motion_matching, a_root_bone_that_rests_turned_travels_where_the_body_faces) {
    const an::Skeleton sk = make_biped();
    const auto clip = [&](float x, float z, an::Quat rest, float turn) {
        an::ClipSource src;
        src.name = "run";
        src.duration = 1;
        src.sample_rate = 30;
        src.root_bone = "root";
        src.settings.loop = true;
        an::BoneCurves root;
        root.bone = "root";
        root.has_t = root.has_r = true;
        for (int k = 0; k <= 30; ++k) {
            const float t = static_cast<float>(k) / 30;
            const an::Quat q = an::qmul(an::qaxis_angle({0, 1, 0}, turn * t * 0.01745329252f), rest);
            const float place[] = {x * t, 0, z * t}, slope[] = {x, 0, z}, turned[] = {q.x, q.y, q.z, q.w};
            for (std::size_t c = 0; c < 3; ++c) root.t[c].keys.push_back({t, place[c], slope[c], slope[c], false});
            for (std::size_t c = 0; c < 4; ++c) root.r[c].keys.push_back({t, turned[c], 0, 0, false});
        }
        src.bones.push_back(root);
        return an::compress(src, an::Compression{}, &sk);
    };
    const auto hash = [](const an::RootDelta& d) { return jage::core::xxh64(&d, sizeof d, 0); };
    for (const float turn : {0.0f, 60.0f}) {
        const an::RootDelta even = an::root_motion(clip(1, 4, {}, turn), 0.3f, 1.2f);
        std::printf("    an even root turning %.0f degrees a second: %016llx\n", static_cast<double>(turn), static_cast<unsigned long long>(hash(even)));
        JAGE_CHECK(hash(even) == (turn == 0 ? 0xe67960245e38934cull : 0x579c77896d5e3187ull));
        for (const an::Vec3 axis : {an::Vec3{1, 0, 0}, an::Vec3{0, 1, 0}, an::Vec3{0, 0, 1}})
            for (const float rest : {-90.0f, 90.0f, 180.0f}) {
                const an::RootDelta d = an::root_motion(clip(1, 4, an::qaxis_angle(axis, rest * 0.01745329252f), turn), 0.3f, 1.2f);
                JAGE_CHECK(an::length(an::sub(even.position, d.position)) < 0.001f && an::qangle(an::qmul(even.rotation, an::qconj(d.rotation))) < 0.001f);
            }
    }
    const an::Quat biped = an::qaxis_angle({0, 1, 0}, -1.570796327f);
    const std::array<jage::schema::Vec2, 3> ways{{{0, 4}, {4, 0}, {-4, 0}}};
    std::vector<an::Clip> clips;
    an::PoseDbDocument doc;
    for (const auto way : ways) {
        clips.push_back(clip(way.x, way.y, biped, 0));
        doc.clips.push_back({"0000000000000001", 1u, true, 0, 0, 0});
    }
    const an::Clip* ptrs[] = {&clips[0], &clips[1], &clips[2]};
    an::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(an::build_pose_database(doc, sk, nullptr, ptrs, db, warnings, error));
    for (std::size_t i = 0; i < 3; ++i) {
        std::array<an::TrajectoryPoint, 3> path{};
        for (std::size_t h = 0; h < 3; ++h) path[h] = {db.horizons[h], {ways[i].x * db.horizons[h], ways[i].y * db.horizons[h]}, 0};
        std::array<float, an::kFeatureDim> query{};
        an::build_pose_query(db, -1, path, query);
        an::PoseSearchParams params;
        params.tag_mask = 1;
        JAGE_CHECK(an::search_pose_database(db, query, params).clip_index == static_cast<std::int32_t>(i));
    }
}

// Bug: a way a take keeps in the pose stood in the database, in the stride's speed and in distance matching as the figure's as well.
JAGE_TEST(motion_matching, every_reader_of_a_takes_travel_has_the_way_the_figure_goes) {
    constexpr float kSpeed = 2, kTurn = 1;  // metres and radians a second
    const an::Skeleton sk = make_biped();
    std::vector<an::Clip> clips;
    an::PoseDbDocument doc;
    for (const bool ground : {false, true}) for (const bool rotation : {false, true}) {
        clips.push_back(make_loco_clip(sk, "run", 0, kSpeed, rotation ? kTurn : 0.0f, false, false));
        clips.back().settings.bake_xz = ground;
        clips.back().settings.bake_rotation = rotation;
        doc.clips.push_back({"0000000000000001", 1u, false, 0, 0, 0});
    }
    std::vector<const an::Clip*> ptrs;
    for (const an::Clip& c : clips) ptrs.push_back(&c);
    an::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(an::build_pose_database(doc, sk, nullptr, ptrs, db, warnings, error));
    const auto raw = [&](std::size_t clip, std::uint32_t c) {
        const auto& f = db.frames[db.clip_infos[clip].first_frame + 6].features;
        return f[c] / (db.sqrt_weight[c] * db.inv_std[c]) + db.mean[c];
    };
    for (std::size_t i = 0; i < clips.size(); ++i) {
        const an::Clip& c = clips[i];
        const float goes = c.settings.bake_xz ? 0 : kSpeed;
        const an::RootDelta figure = an::root_motion(c, 0, 0.4f);
        const float stride = an::clip_travel_velocity(c, 0.1f, 1).z, hips = raw(i, 14), path = raw(i, an::kPoseFeatureDim + 5), faces = raw(i, an::kPoseFeatureDim + 6);
        const an::DistanceCurve curve = an::distance_curve(c, "start", error);
        const float metres = curve.keys.empty() ? 0 : curve.keys.back().metres;
        // a body of its own, moved by the matched take and asked for the way the figure goes
        an::reset_system();
        an::PoseDbDocument one;
        one.clips.push_back(doc.clips[i]);
        an::PoseDatabase own;
        JAGE_CHECK(an::build_pose_database(one, sk, nullptr, std::span(ptrs).subspan(i, 1), own, warnings, error));
        an::register_pose_database(0x181105u, own);
        ecs::World w;
        const ecs::Entity e = w.create<sc::Transform, an::Animator, an::MotionMatcher>();
        w.get<an::Animator>(e)->apply_root_motion = true;
        w.get<an::MotionMatcher>(e)->database.id = 0x181105u;
        w.get<an::MotionMatcher>(e)->search_interval = 10;
        for (const float h : db.horizons) w.get<an::MotionMatcher>(e)->trajectory.push_back({h, {0, goes * h}, 0});
        const auto drawn = [&](int ticks) {  // the root's place and the take's time
            for (int k = 0; k < ticks; ++k) { an::tick_world(w, 1.0 / 60); an::present_world(w, 1.0f, 1.0f / 60); }
            const auto* at = w.get_read<sc::Transform>(e);
            return std::pair{an::add(at->position, an::qrotate(at->rotation, an::last_pose(w, e)[0].t)).z, static_cast<float>(jage::core::local_time(w.get_read<an::MotionMatchState>(e)->clip_time))};
        };
        const auto before = drawn(4), after = drawn(20);
        const float went = after.first - before.first, played = after.second - before.second;
        an::forget_world(w);
        std::printf("    way in the %s, turn in the %s: the figure goes %.3f m in 0.4 s; stride %.3f m/s, start curve %.3f m, database hips %.3f m/s and path %.3f m, facing %.4f; the matched body goes %.3f m in %.3f s\n",
                    c.settings.bake_xz ? "pose" : "figure", c.settings.bake_rotation ? "pose" : "figure", static_cast<double>(figure.position.z), static_cast<double>(stride), static_cast<double>(metres), static_cast<double>(hips), static_cast<double>(path), static_cast<double>(faces), static_cast<double>(went), static_cast<double>(played));
        JAGE_CHECK(std::abs(figure.position.z - 0.4f * goes) < 0.005f && an::qangle(figure.rotation) < 0.001f);
        JAGE_CHECK(std::abs(stride - goes) < 0.01f && std::abs(metres - goes) < 0.01f);
        JAGE_CHECK(std::abs(hips - kSpeed) < 0.02f && std::abs(path - 0.4f * goes) < 0.01f && std::abs(faces) < 0.001f);
        JAGE_CHECK(went > 0.5f && std::abs(went - kSpeed * played) < 0.01f);
    }
}

namespace {
// Two legs of 0.88 m under hips 0.85 m high; a planted ankle is 0.08 m over the ground and the ball of the foot 0.02 m.
struct Stride {
    static constexpr float kStep = 0.505361f;  // radians a straight leg leans with its ankle at 0.08 m
    an::Skeleton rig;
    Stride() {
        rig.names = {"root", "Hips", "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "LeftToes", "RightUpperLeg", "RightLowerLeg", "RightFoot", "RightToes"};
        rig.parents = {-1, 0, 1, 2, 3, 4, 1, 6, 7, 8};
        const auto at = [](float x, float y, float z) { return an::Bone{{x, y, z}, {}, {1, 1, 1}}; };
        rig.rest = {an::Bone{}, at(0, 0.85f, 0), at(0.1f, 0, 0), at(0, -0.44f, 0), at(0, -0.44f, 0), at(0, -0.06f, 0.14f), at(-0.1f, 0, 0), at(0, -0.44f, 0), at(0, -0.44f, 0), at(0, -0.06f, 0.14f)};
    }
    static an::Quat pitch(float radians) { return an::qaxis_angle({1, 0, 0}, radians); }
    // Each leg by how far it leans to the front and how far its knee is bent, radians; the feet stay level.
    an::Pose pose(float left, float left_knee, float right, float right_knee) const {
        an::Pose p = rig.rest;
        const auto leg = [&p](std::size_t hip, float lean, float knee) { p[hip].r = pitch(-lean - knee / 2), p[hip + 1].r = pitch(knee), p[hip + 2].r = pitch(lean - knee / 2); };
        leg(2, left, left_knee), leg(6, right, right_knee);
        return p;
    }
    an::Clip take(const an::Pose& stands) const {
        an::ClipSource src;
        src.name = "stands";
        src.duration = 1;
        src.sample_rate = 30;
        src.root_bone = "root";
        src.settings.loop = true;
        for (std::size_t i = 1; i < stands.size(); ++i) {
            an::BoneCurves bone;
            bone.bone = rig.names[i];
            bone.has_t = bone.has_r = true;
            for (const float at : {0.0f, 1.0f}) {
                const an::Bone& b = stands[i];
                const float place[] = {b.t.x, b.t.y, b.t.z}, turned[] = {b.r.x, b.r.y, b.r.z, b.r.w};
                for (std::size_t c = 0; c < 3; ++c) bone.t[c].keys.push_back({at, place[c], 0, 0, false});
                for (std::size_t c = 0; c < 4; ++c) bone.r[c].keys.push_back({at, turned[c], 0, 0, false});
            }
            src.bones.push_back(bone);
        }
        return an::compress(src, an::Compression{}, &rig);
    }
    // The lowest any ankle is under 0.08 m and any ball under 0.02 m, metres, and the farthest a knee lies behind its leg.
    struct Look { float deep = 0, behind = 0; };
    Look look(const an::Pose& local) const {
        an::Pose m;
        rig.to_model(local, m);
        Look l;
        for (const std::size_t hip : {std::size_t{2}, std::size_t{6}}) {
            const an::Vec3 line = an::normalize(an::sub(m[hip + 2].t, m[hip].t)), off = an::sub(m[hip + 1].t, m[hip].t), front = an::cross(line, {1, 0, 0});
            l.deep = std::max({l.deep, 0.08f - m[hip + 2].t.y, 0.02f - m[hip + 3].t.y});
            l.behind = std::max(l.behind, -an::dot(off, front));
        }
        return l;
    }
    // Metres the ankle or the ball that moved farthest went between two poses.
    float moved(const an::Pose& a, const an::Pose& b) const {
        an::Pose ma, mb;
        rig.to_model(a, ma), rig.to_model(b, mb);
        float far = 0;
        for (const std::size_t i : {std::size_t{4}, std::size_t{5}, std::size_t{8}, std::size_t{9}}) far = std::max(far, an::length(an::sub(ma[i].t, mb[i].t)));
        return far;
    }
};
}  // namespace

// Bug: each joint faded by itself, so a leg that changed from behind to the front passed straight through the ground.
JAGE_TEST(motion_matching, a_leg_that_swings_to_the_front_over_a_change_of_take_stays_over_the_ground) {
    const Stride s;
    const an::Clip takes[] = {s.take(s.pose(-Stride::kStep, 0, Stride::kStep, 0)), s.take(s.pose(Stride::kStep, 0, -Stride::kStep, 0))};
    const an::Clip* ptrs[] = {&takes[0], &takes[1]};
    an::PoseDbDocument doc;
    doc.clips = {{"0000000000000001", 1u, true, 0, 0, 0}, {"0000000000000002", 2u, true, 0, 0, 0}};
    an::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(an::build_pose_database(doc, s.rig, nullptr, ptrs, db, warnings, error));
    for (const int rate : {30, 60, 144}) {
        an::reset_system();
        an::register_pose_database(0x181106u, db);
        ecs::World w;
        const ecs::Entity e = w.create<sc::Transform, an::Animator, an::MotionMatcher>();
        w.get<an::MotionMatcher>(e)->database.id = 0x181106u;
        w.get<an::MotionMatcher>(e)->tag_mask = 1;
        const auto frame = [&] {
            an::tick_world(w, 1.0 / rate);
            an::present_world(w, 1.0f, 1.0f / static_cast<float>(rate));
            return an::last_pose(w, e);
        };
        for (int i = 0; i < 6; ++i) (void)frame();
        const an::Pose before = an::last_pose(w, e);
        w.get<an::MotionMatcher>(e)->tag_mask = 2;
        an::Pose drawn = frame();
        const float first = s.moved(before, drawn);
        float deep = s.look(drawn).deep;
        for (int i = 1; i < rate; ++i) drawn = frame(), deep = std::max(deep, s.look(drawn).deep);
        const float left = s.moved(drawn, s.pose(Stride::kStep, 0, -Stride::kStep, 0));
        const auto* state = w.get_read<an::MotionMatchState>(e);
        std::printf("    %d frames a second: a foot goes %.1f mm under the ground at most, %.2f mm in the frame of the change, and ends %.2f mm off the take\n", rate, 1000.0 * static_cast<double>(deep), 1000.0 * static_cast<double>(first), 1000.0 * static_cast<double>(left));
        JAGE_CHECK(state->clip_index == 1 && deep < 0.01f && first < 0.002f && left < 0.002f);
        an::forget_world(w);
    }
}

// The bound is the takes' own: a change in flight goes on without a jump, and a foot whose take puts it lower gets there.
JAGE_TEST(motion_matching, a_second_change_in_flight_and_a_step_down_keep_their_place) {
    const Stride s;
    const an::Pose back = s.pose(-Stride::kStep, 0, Stride::kStep, 0), front = s.pose(Stride::kStep, 0, -Stride::kStep, 0);
    an::Pose down = back;
    down[1].t.y -= 0.2f;
    const an::Inertializer::Feet feet{&s.rig, {4, 8}, {5, 9}};
    constexpr float dt = 1.0f / 60;
    float apart = 0, off = 0;
    for (int at = 1; at < 20; ++at) {
        an::Inertializer in;
        const auto frame = [&](const an::Pose& source, const an::Pose* from) {
            an::Pose p = source;
            if (from != nullptr) {
                const an::Inertializer::Cut cut{*from, *from, *from, source, source, dt, dt};
                in.step(p, dt, 0.2f, &cut, &feet);
            } else {
                in.step(p, dt, 0.2f, nullptr, &feet);
            }
            return p;
        };
        (void)frame(back, nullptr);
        an::Pose drawn = frame(front, &back);
        for (int i = 1; i < at; ++i) drawn = frame(front, nullptr);
        an::Inertializer alone = in;
        an::Pose goes_on = front;
        alone.step(goes_on, dt, 0.2f, nullptr, &feet);
        apart = std::max(apart, s.moved(goes_on, frame(down, &front)));
        for (int i = 0; i < 60; ++i) drawn = frame(down, nullptr);
        off = std::max(off, s.moved(drawn, down));
    }
    std::printf("    a second change 1 to 19 frames after the first draws a foot %.3f mm from where it goes without one, and it ends %.2f mm off the lower take\n", 1000.0 * static_cast<double>(apart), 1000.0 * static_cast<double>(off));
    JAGE_CHECK(apart < 1e-4f && off < 0.002f);
}

// Bug: the knee of a take a few degrees over straight threw the other take's knee behind its leg in the frame of the change, and the
// knee of a raised leg went to the back.
JAGE_TEST(motion_matching, a_knee_over_straight_in_one_take_takes_no_step_at_a_change) {
    const Stride s;
    constexpr float dt = 1.0f / 60, kDegrees = 0.01745329252f, kBehind = 0.0116f;  // half a leg by the sine of one and a half degrees
    struct Change { const char* what; float from, from_knee, to, to_knee; };
    for (const Change& c : {Change{"from 30 degrees to -3", 0, 30, 0, -3}, Change{"from -3 degrees to 30", 0, -3, 0, 30}, Change{"-3 degrees in both, a small step", 0.1f, -3, -0.1f, -3},
                            Change{"-3 degrees in both, a whole step", -Stride::kStep, -3, Stride::kStep, -3}, Change{"straight in both, a whole step", -Stride::kStep, 0, Stride::kStep, 0}}) {
        for (const bool toes : {true, false}) {
            const an::Inertializer::Feet feet{&s.rig, {4, 8}, {toes ? 5 : -1, toes ? 9 : -1}};
            const an::Pose from = s.pose(c.from, c.from_knee * kDegrees, -c.from, c.from_knee * kDegrees), to = s.pose(c.to, c.to_knee * kDegrees, -c.to, c.to_knee * kDegrees);
            an::Inertializer in;
            an::Pose drawn = from;
            in.step(drawn, dt, 0.2f, nullptr, &feet);
            const an::Inertializer::Cut cut{from, from, from, to, to, dt, dt};
            const float low = std::max(s.look(from).deep, s.look(to).deep);
            float first = 0, widest = 0, behind = 0, deep = 0;
            for (int i = 0; i < 60; ++i) {
                an::Pose p = to, before, now;
                in.step(p, dt, 0.2f, i == 0 ? &cut : nullptr, &feet);
                s.rig.to_model(drawn, before), s.rig.to_model(p, now);
                const float step = std::max(an::length(an::sub(now[3].t, before[3].t)), an::length(an::sub(now[7].t, before[7].t)));
                if (i == 0) first = step;
                const Stride::Look l = s.look(p);
                widest = std::max(widest, step), behind = std::max(behind, l.behind), deep = std::max(deep, l.deep - low), drawn = p;
            }
            std::printf("    knees %s, %s: %.2f mm in the frame of the change, %.1f mm at most in one, %.2f mm behind the leg, a foot %.2f mm under both takes\n", c.what, toes ? "with toes" : "without toes", 1000.0 * static_cast<double>(first), 1000.0 * static_cast<double>(widest), 1000.0 * static_cast<double>(behind), 1000.0 * static_cast<double>(deep));
            const float most = std::abs(c.to - c.from) > 0.5f ? 0.09f : 0.02f;
            JAGE_CHECK(first < 1e-4f && widest < most && behind < kBehind && deep < 0.002f && s.moved(drawn, to) < 0.002f);
        }
    }
}

// Bug: a knee that straightened fast at a change went past straight and bent the other way.
JAGE_TEST(motion_matching, a_knee_that_straightens_over_a_change_bends_to_no_other_side) {
    const Stride s;
    constexpr float dt = 1.0f / 60, kDegrees = 0.01745329252f;
    const an::Inertializer::Feet feet{&s.rig, {4, 8}, {5, 9}};
    for (const float speed : {600.0f, 1000.0f}) {
        // the old take's knees lose `speed` degrees a second from 22 on, the new one's stand at 2
        const auto old = [&](float seconds) { const float knee = (22 - speed * seconds) * kDegrees; return s.pose(0.1f, knee, -0.1f, knee); };
        const an::Pose from = old(0), end = old(dt), to = s.pose(0.1f, 2 * kDegrees, -0.1f, 2 * kDegrees);
        an::Inertializer in;
        an::Pose p = from;
        in.step(p, dt, 0.2f, nullptr, &feet);
        const an::Inertializer::Cut cut{from, from, end, to, to, dt, dt};
        float behind = 0;
        for (int i = 0; i < 40; ++i) {
            p = to;
            in.step(p, dt, 0.2f, i == 0 ? &cut : nullptr, &feet);
            behind = std::max(behind, s.look(p).behind);
        }
        std::printf("    knees that straighten by %.0f degrees a second lie %.2f mm behind the leg at most\n", static_cast<double>(speed), 1000.0 * static_cast<double>(behind));
        JAGE_CHECK(behind < 1e-4f && s.moved(p, to) < 0.002f);
    }
}

JAGE_TEST(motion_matching, ten_thousand_frame_search_stays_within_budget) {
    const an::Skeleton sk = make_biped();
    // Build a 10,200-frame database (34 clips x 10 s @ 30 Hz) spanning diverse speeds and turns.
    std::vector<an::Clip> clips;
    clips.reserve(34);
    an::PoseDbDocument doc;
    doc.name = "bench_10k";
    for (int i = 0; i < 34; ++i) {
        const float angle = static_cast<float>(i) * 0.1848f;
        const float speed = 0.5f + static_cast<float>(i % 7) * 0.9f;
        double s = 0, c = 1;
        jage::core::detmath::sincos(static_cast<double>(angle), s, c);
        clips.push_back(make_loco_clip(sk, "c" + std::to_string(i), speed * static_cast<float>(s), speed * static_cast<float>(c),
                                       (i % 3 - 1) * 0.4f, true, false, 10.0f));
        doc.clips.push_back({"0000000000000001", 1u, true, 0.0f, 0.0f, 0.0f});
    }
    std::vector<const an::Clip*> ptrs;
    for (const an::Clip& c : clips) ptrs.push_back(&c);
    an::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(an::build_pose_database(doc, sk, nullptr, ptrs, db, warnings, error));
    JAGE_CHECK(db.frames.size() >= 10000);

    jage::core::Rng rng = jage::core::Rng::stream(0x1811B0u, "animation");
    std::vector<std::array<float, an::kFeatureDim>> queries(64);
    for (int i = 0; i < 64; ++i) {
        const float vx = static_cast<float>(rng.uniform() * 8.0 - 4.0);
        const float vz = static_cast<float>(rng.uniform() * 8.0 - 4.0);
        const float yaw = static_cast<float>(rng.uniform() * 120.0 - 60.0);
        const an::TrajectoryPoint traj[3] = {
            {0.20f, {vx * 0.20f, vz * 0.20f}, yaw * 0.33f},
            {0.40f, {vx * 0.40f, vz * 0.40f}, yaw * 0.66f},
            {0.60f, {vx * 0.60f, vz * 0.60f}, yaw},
        };
        an::build_pose_query(db, static_cast<std::int32_t>(rng.next_u64() % db.frames.size()), traj, queries[static_cast<std::size_t>(i)]);
    }

    auto measure = [&]() -> double {
        std::vector<double> us_samples;
        us_samples.reserve(15);
        std::uint64_t pruned = 0, scanned = 0;
        an::PoseSearchParams sp;
        for (int round = 0; round < 15; ++round) {
            const jage::core::Nanoseconds t0 = jage::core::now();
            for (const auto& q : queries) {
                const an::PoseSearchResult r = an::search_pose_database(db, q, sp);
                pruned += r.blocks_pruned;
                scanned += r.blocks_scanned;
            }
            const double us_per_q = static_cast<double>(jage::core::now() - t0) / 1000.0 / static_cast<double>(queries.size());
            us_samples.push_back(us_per_q);
        }
        std::sort(us_samples.begin(), us_samples.end());
        const double median_us = us_samples[us_samples.size() / 2];
        const double prune_pct = (pruned + scanned) > 0 ? (100.0 * static_cast<double>(pruned) / static_cast<double>(pruned + scanned)) : 0.0;
        std::printf("motion_matching.bench_10k: %zu frames (%zu blocks), %.2f us/search median, %.1f%% blocks pruned\n",
                    db.frames.size(), db.blocks.size(), median_us, prune_pct);
        return median_us;
    };
    const jage::core::Nanoseconds asked = jage::core::now();
    for (const auto& q : queries) (void)an::explain_pose_search(db, q, {});
    std::printf("    ranking every row for one tick of the Animation Rewind window: %.2f us\n", static_cast<double>(jage::core::now() - asked) / 1000.0 / static_cast<double>(queries.size()));
#if defined(__OPTIMIZE__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#if !(defined(__has_feature) && (__has_feature(address_sanitizer) || __has_feature(thread_sanitizer)))
    jage::test::timing_bound("animation.motion_matching 10k-frame search", jage::test::Bound::Below, 150.0, "us per search (10k frames)", measure);
#else
    (void)measure();
#endif
#else
    (void)measure();
#endif
}

JAGE_TEST(distance, a_distance_state_takes_the_base_layer_and_yields_it_to_pose_search) {
    an::reset_system();
    const auto rig = make_biped();
    an::register_pose_database(0x181104u, build_test_db(rig));
    an::register_clip(0x101u, make_loco_clip(rig, "start", 0, 2, 0, false, true));
    an::Graph g;
    g.motions.push_back(an::Motion{"Start", "0000000000000101", an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    an::State st;
    st.name = "Start"; st.motion = 0; st.distance = "start";
    an::Machine m;
    m.states = {0}; m.default_state = 0;
    an::Layer layer;
    layer.states = {st}; layer.machines = {m};
    g.layers = {layer};
    an::register_graph(0x201u, g);
    an::Avatar av;
    av.skeleton = rig;
    an::register_avatar(0x301u, av);
    ecs::World w;
    const auto e = w.create<sc::Transform, an::Animator, an::MotionMatcher, an::DistanceMatch, an::CapsuleMotion>();
    w.get<an::Animator>(e)->graph.id = 0x201u;
    w.get<an::Animator>(e)->avatar.id = 0x301u;
    w.get<an::MotionMatcher>(e)->database.id = 0x181104u;
    std::uint32_t serial = 0;
    for (bool match : {false, true, false}) {
        w.get<an::DistanceMatch>(e)->enabled = match;
        w.get<an::DistanceMatch>(e)->start_distance = 1;
        an::tick_world(w, 1.0 / 60);
        an::present_world(w, 1, 1.0f / 60);
        const auto& mm = *w.get<an::MotionMatchState>(e);
        JAGE_CHECK(mm.active != match && mm.jump_serial > serial);
        serial = mm.jump_serial;
        if (match) {
            JAGE_CHECK(an::stats().mm_searches == 0);
            JAGE_CHECK(std::abs(w.get<an::DistanceMatch>(e)->sample_time - 0.5f) < 1e-5f);
        } else JAGE_CHECK(an::stats().mm_searches == 1);
    }
    an::forget_world(w);
}

JAGE_TEST(lod, a_postponed_motion_match_decays_for_the_elapsed_frames) {
    an::reset_system();
    an::register_pose_database(0x181109u, build_test_db(make_biped()));
    ecs::World w;
    const auto settings = w.create<an::AnimationBudget>();
    const auto actor = [&] {
        const auto e = w.create<an::Animator, an::MotionMatcher, an::AnimationLod, sc::Transform>();
        w.get<an::MotionMatcher>(e)->database.id = 0x181109u;
        w.get<an::AnimationLod>(e)->cost_us = 10;
        return e;
    };
    const auto reference = actor(), reduced = actor(), rival = actor();
    auto& budget = *w.get<an::AnimationBudget>(settings);
    budget.local_player.id = reference.id();
    budget.frame_us = 30;
    float expected = 0;
    for (int i = 0; i < 5; ++i) {
        w.get<an::AnimationBudget>(settings)->frame_us = i < 2 ? 30u : 20u;
        w.get<an::AnimationLod>(rival)->priority = i == 3 ? 0.0f : 5.0f;
        an::tick_world(w, 1.0 / 60);
        for (auto e : {reference, reduced}) {
            auto& m = *w.get<an::MotionMatchState>(e);
            m.active = true;
            m.clip_index = m.previous_clip_index = i == 0 ? 0 : 2;
            m.jump_serial = i == 0 ? 1u : 2u;
            m.clip_time = jage::core::loop_time(0.35 + i / 60.0);
            m.previous_clip_time = jage::core::loop_time(0.35 + (i - 1) / 60.0);
        }
        an::present_world(w, 1, 1.0f / 60);
        if (i == 3) expected = an::last_pose(w, reference).front().t.z;
    }
    const float shown = an::last_pose(w, reduced).front().t.z;
    std::printf("    blended root %.6f m, reference %.6f m\n", static_cast<double>(shown), static_cast<double>(expected));
    JAGE_CHECK(an::stats().interpolated == 1 && std::abs(shown - expected) < 0.0001f);
    an::forget_world(w);
}
