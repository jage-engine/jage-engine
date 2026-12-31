#include "jage/character/starter_kits.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <type_traits>

#include "jage/character/camera.hpp"
#include "jage/character/first_person.hpp"
#include "jage/character/third_person.hpp"
#include "jage/character/top_down.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/scene/transform.hpp"

namespace jage::character {
namespace {

constexpr float kDt = 1.0f / 60.0f;
constexpr float kAspect = 16.0f / 9.0f;

template <class T>
void hash_pod(std::uint64_t& h, const T& value) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    const auto* bytes = reinterpret_cast<const unsigned char*>(&value);
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        h ^= static_cast<std::uint64_t>(bytes[i]);
        h *= 1099511628211ull;
    }
}

bool projected_visible(const renderer::ViewOverride& view, schema::Vec3 world_point) noexcept {
    if (!view.active) return false;
    renderer::ExtractedCamera drawn{};
    renderer::apply_view(drawn, view);
    const schema::Vec3 vp = renderer::world_to_viewport_point(drawn.camera, drawn.world, kAspect, world_point);
    return std::isfinite(vp.x) && std::isfinite(vp.y) && std::isfinite(vp.z) &&
           vp.z > 0.0f && vp.x >= 0.05f && vp.x <= 0.95f && vp.y >= 0.05f && vp.y <= 0.95f;
}

struct SingleRun {
    bool pose_ok = false;
    bool camera_ok = false;
    bool target_visible = false;
    bool platform_carried = false;
    bool completed = false;
    std::uint64_t hash = 0;
    std::uint32_t ticks = 0;
    double tick_us = 0;
    schema::Vec3 final_position{};
};

SingleRun execute_once(StarterKit kit) {
    JAGE_PROFILE_ZONE("character.starter_kit", "character");
    physics::link_physics_components();
    ecs::World world;
    const StarterKitScene sc = make_starter_kit_scene(world, kit);
    physics::sync(world);

    auto& tr = *world.get<scene::Transform>(sc.character);
    auto& motor = *world.get<physics::CharacterMotor>(sc.character);
    renderer::ViewOverride base{};
    base.active = true;
    SingleRun out{};
    const auto start_ns = platform::monotonic_ns();
    std::uint32_t ticks = 0;

    auto step_kit = [&](const physics::MotorInput& in, bool crouch, bool use, bool blocked_try, float zoom,
                        bool move_to, schema::Vec3d goal, ecs::Entity pick_target, CharacterUse* ev) {
        ++ticks;
        if (kit == StarterKit::ThirdPerson) {
            auto& tp = *world.get<ThirdPerson>(sc.character);
            ThirdPersonInput stance{crouch, false};
            step(world, sc.character, tr, motor, tp, stance, in, kDt);
            if (use) {
                const schema::Vec3 eye{tr.position.x, tr.position.y + 1.5f * stance_scale(world, sc.character), tr.position.z};
                const schema::Vec3 dir = aim_direction(blocked_try ? 180.0f : 0.0f, 0.0f);
                bool saw_blocked = false;
                const UseHit hit = find_use_target(world, sc.character, eye, dir, 3.5f, physics::kAllLayers, &saw_blocked);
                if (hit.entity.valid()) {
                    if (auto* t = world.get<UseTarget>(hit.entity); t && t->enabled && !t->locked) {
                        ++t->uses;
                        t->last_actor = {sc.character.id()};
                        if (ev) *ev = {{sc.character.id()}, {hit.entity.id()}, UseOutcome::Activated};
                    }
                } else if (ev) {
                    *ev = {{sc.character.id()}, {}, saw_blocked ? UseOutcome::Blocked : UseOutcome::None};
                }
            }
        } else if (kit == StarterKit::FirstPerson) {
            auto& fp = *world.get<FirstPerson>(sc.character);
            FirstPersonControl fp_in{};
            fp_in.crouch = crouch;
            fp_in.yaw = blocked_try ? 180.0f : 0.0f;
            fp_in.view_distance = zoom != 0.0f
                                      ? std::clamp(fp.view_distance - zoom * fp.zoom_speed, fp.min_distance, fp.max_distance)
                                      : -1.0f;
            fp_in.use = use;
            step_first_person(world, sc.character, tr, motor, fp, &fp_in, in, kDt, ev);
        } else {
            auto& td = *world.get<TopDown>(sc.character);
            TopDownControl td_in{};
            td_in.camera_distance = zoom != 0.0f
                                        ? std::clamp(td.camera_distance - zoom * td.zoom_speed, td.min_distance, td.max_distance)
                                        : -1.0f;
            td_in.move_to = move_to;
            td_in.target_point = goal;
            td_in.use = use;
            td_in.target_requested = pick_target.valid();
            td_in.selected_target = {pick_target.valid() ? pick_target.id() : 0};
            step_top_down(world, sc.character, tr, motor, td, &td_in, in, kDt, ev);
        }
    };

    // 1. Settle on spawn floor.
    for (int i = 0; i < 4; ++i) step_kit({}, false, false, false, 0.0f, false, {}, {}, nullptr);

    // 2. Sample camera without mutating the world and verify wall clearance + target visibility.
    const std::uint64_t before_cam_hash = ecs::world_hash(world);
    const CameraSample initial_cam = sample_camera({world, nullptr, nullptr, kAspect}, sc.camera, base);
    bool camera_ok = (ecs::world_hash(world) == before_cam_hash) && initial_cam.view.active;
    if (kit != StarterKit::TopDown) camera_ok = camera_ok && initial_cam.view.position.z > -0.80;
    else camera_ok = camera_ok && initial_cam.view.position.y > 8.0;
    const schema::Vec3 target_pos = world.get_read<scene::Transform>(sc.target)->position;
    const bool target_visible = projected_visible(initial_cam.view, target_pos);

    // 3. Scripted target interaction: clear target activates once, blocked target behind wall is refused.
    CharacterUse clear_ev{};
    CharacterUse blocked_ev{};
    if (kit == StarterKit::TopDown) {
        renderer::ExtractedCamera drawn{};
        renderer::apply_view(drawn, initial_cam.view);
        const auto vp_clear = renderer::world_to_viewport_point(drawn.camera, drawn.world, kAspect, target_pos);
        const auto pick_clear = pick_top_down(world, initial_cam.view, kAspect, {vp_clear.x, vp_clear.y}, 0.0f, sc.character);
        step_kit({}, false, true, false, 0.0f, false, {}, pick_clear.target, &clear_ev);
        step_kit({}, false, false, false, 0.0f, false, {}, {}, nullptr);
        const auto blocked_pos = world.get_read<scene::Transform>(sc.blocked_target)->position;
        const auto vp_blocked = renderer::world_to_viewport_point(drawn.camera, drawn.world, kAspect, blocked_pos);
        const auto pick_blocked = pick_top_down(world, initial_cam.view, kAspect, {vp_blocked.x, vp_blocked.y}, 0.0f, sc.character);
        step_kit({}, false, true, false, 0.0f, false, {}, pick_blocked.target, &blocked_ev);
        step_kit({}, false, false, false, 0.0f, false, {}, {}, nullptr);
    } else {
        step_kit({}, false, true, false, 0.0f, false, {}, {}, &clear_ev);
        step_kit({}, false, false, false, 0.0f, false, {}, {}, nullptr);
        step_kit({}, false, true, true, 0.0f, false, {}, {}, &blocked_ev);
        step_kit({}, false, false, true, 0.0f, false, {}, {}, nullptr);
    }
    const bool completed = clear_ev.outcome == UseOutcome::Activated &&
                           blocked_ev.outcome == UseOutcome::Blocked &&
                           world.get_read<UseTarget>(sc.target)->uses == 1 &&
                           world.get_read<UseTarget>(sc.blocked_target)->uses == 0;

    // 4. Scripted movement and kit-specific camera/stance transition.
    bool pose_ok = false;
    if (kit == StarterKit::ThirdPerson) {
        physics::MotorInput walk{};
        walk.y = 1.0f;
        walk.gait = physics::Gait::Walk;
        for (int i = 0; i < 20; ++i) step_kit(walk, true, false, false, 0.0f, false, {}, {}, nullptr);
        const auto* tp = world.get_read<ThirdPerson>(sc.character);
        const CameraSample moved_cam = sample_camera({world, nullptr, nullptr, kAspect}, sc.camera, base);
        camera_ok = camera_ok && moved_cam.view.active && moved_cam.view.position.z > -0.80;
        pose_ok = tr.position.z > 0.35f && tp && tp->crouched && stance_scale(world, sc.character) < 0.8f;
    } else if (kit == StarterKit::FirstPerson) {
        auto& fp = *world.get<FirstPerson>(sc.character);
        fp.view_distance = 4.0f;
        renderer::ViewOverride prev{};
        bool saw_follow = false, saw_fp = false;
        for (int i = 0; i < 12; ++i) {
            physics::MotorInput walk{};
            walk.y = 1.0f;
            walk.gait = physics::Gait::Walk;
            step_kit(walk, false, false, false, 0.8f, false, {}, {}, nullptr);
            const auto s = sample_camera({world, nullptr, nullptr, kAspect, prev.active ? &prev : nullptr, 0.35f}, sc.camera, base);
            prev = s.view;
            saw_follow |= !s.first_person;
            saw_fp |= s.first_person;
            camera_ok = camera_ok && s.view.position.z > -0.80;
        }
        pose_ok = tr.position.z > 0.25f && saw_follow && saw_fp;
    } else {
        renderer::ExtractedCamera drawn{};
        renderer::apply_view(drawn, initial_cam.view);
        const auto vp_goal = renderer::world_to_viewport_point(drawn.camera, drawn.world, kAspect, {-2.2f, 0.0f, 1.2f});
        const auto picked = pick_top_down(world, initial_cam.view, kAspect, {vp_goal.x, vp_goal.y}, 0.0f, sc.character);
        step_kit({}, false, false, false, 0.0f, true, picked.world_point, {}, nullptr);
        for (int i = 0; i < 36; ++i) step_kit({}, false, false, false, 0.0f, false, {}, {}, nullptr);
        const CameraSample moved_cam = sample_camera({world, nullptr, nullptr, kAspect}, sc.camera, base);
        camera_ok = camera_ok && moved_cam.view.active && moved_cam.view.position.y > 8.0 &&
                    std::fabs(moved_cam.view.position.x - static_cast<double>(tr.position.x)) < 1.0;
        pose_ok = picked.has_ground && tr.position.x < -0.9f && tr.position.z > 0.45f;
    }

    // 5. Moving kinematic platform carry and post-carry camera check.
    tr.position = {6.0f, 0.5f, 0.0f};
    motor.ground = {};
    motor.planar_velocity = {};
    motor.vertical_velocity = 0.0f;
    if (kit == StarterKit::TopDown) world.get<TopDown>(sc.character)->has_destination = false;
    physics::sync(world);
    for (int i = 0; i < 4; ++i) step_kit({}, false, false, false, 0.0f, false, {}, {}, nullptr);
    const float start_x = tr.position.x;
    for (int i = 0; i < 10; ++i) {
        world.get<scene::Transform>(sc.platform)->position.x += 0.1f;
        physics::sync(world);
        step_kit({}, false, false, false, 0.0f, false, {}, {}, nullptr);
    }
    const CameraSample carry_cam = sample_camera({world, nullptr, nullptr, kAspect}, sc.camera, base);
    const bool platform_carried = (tr.position.x - start_x) > 0.85f && carry_cam.view.active &&
                                  std::fabs(carry_cam.view.position.x - static_cast<double>(tr.position.x)) < 1.5;

    // Deterministic simulation replay hash across STRICT state (position, rotation, motor, kit, target uses).
    std::uint64_t h = 14695981039346656037ull;
    const std::uint8_t k_tag = static_cast<std::uint8_t>(kit);
    hash_pod(h, k_tag);
    hash_pod(h, tr.position);
    hash_pod(h, tr.rotation);
    hash_pod(h, motor.grounded);
    hash_pod(h, motor.landings);
    hash_pod(h, world.get_read<UseTarget>(sc.target)->uses);
    hash_pod(h, world.get_read<UseTarget>(sc.blocked_target)->uses);
    if (kit == StarterKit::ThirdPerson) {
        const auto& tp = *world.get_read<ThirdPerson>(sc.character);
        hash_pod(h, tp.crouched);
        hash_pod(h, tp.gait);
        hash_pod(h, tp.height);
    } else if (kit == StarterKit::FirstPerson) {
        const auto& fp = *world.get_read<FirstPerson>(sc.character);
        hash_pod(h, fp.yaw);
        hash_pod(h, fp.pitch);
        hash_pod(h, fp.view_distance);
        hash_pod(h, fp.use_count);
    } else {
        const auto& td = *world.get_read<TopDown>(sc.character);
        hash_pod(h, td.camera_distance);
        hash_pod(h, td.use_count);
    }

    const double elapsed_us = static_cast<double>(platform::monotonic_ns() - start_ns) / 1000.0;
    out.pose_ok = pose_ok;
    out.camera_ok = camera_ok;
    out.target_visible = target_visible;
    out.platform_carried = platform_carried;
    out.completed = completed;
    out.hash = h;
    out.ticks = ticks;
    out.tick_us = ticks > 0 ? elapsed_us / static_cast<double>(ticks) : 0.0;
    out.final_position = tr.position;
    physics::release(world);
    return out;
}

bool run_kit_probe(StarterKit kit) {
    const StarterKitResult r = run_starter_kit(kit);
    core::set_probe_metric("kit", starter_kit_name(kit));
    core::set_probe_metric("replay_hash", r.replay_hash);
    core::set_probe_metric("ticks", static_cast<std::uint64_t>(r.ticks));
    core::set_probe_metric("tick_ns", static_cast<std::uint64_t>(std::max(0.0, r.tick_us * 1000.0)));
    core::set_probe_metric("completed", r.completed ? 1u : 0u);
    return r.passed;
}

bool probe_third_person() { return run_kit_probe(StarterKit::ThirdPerson); }
bool probe_first_person() { return run_kit_probe(StarterKit::FirstPerson); }
bool probe_top_down() { return run_kit_probe(StarterKit::TopDown); }

JAGE_TEST_SCENE_PROBE("kit-third-person", "character", &probe_third_person);
JAGE_TEST_SCENE_PROBE("kit-first-person", "character", &probe_first_person);
JAGE_TEST_SCENE_PROBE("kit-top-down", "character", &probe_top_down);

}  // namespace

std::string_view starter_kit_name(StarterKit kit) noexcept {
    switch (kit) {
        case StarterKit::ThirdPerson: return "third-person";
        case StarterKit::FirstPerson: return "first-person";
        case StarterKit::TopDown: return "top-down";
    }
    return "third-person";
}

bool parse_starter_kit(std::string_view text, StarterKit& out) noexcept {
    if (text == "third-person") { out = StarterKit::ThirdPerson; return true; }
    if (text == "first-person") { out = StarterKit::FirstPerson; return true; }
    if (text == "top-down") { out = StarterKit::TopDown; return true; }
    return false;
}

StarterKitScene make_starter_kit_scene(ecs::World& world, StarterKit kit) {
    StarterKitScene sc{};
    sc.kit = kit;

    sc.floor = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(sc.floor)->position = {0, -0.5f, 0};
    world.get<physics::Collider>(sc.floor)->size = {40, 1, 40};

    sc.platform = world.create<scene::Transform, physics::Collider, physics::RigidBody>();
    world.get<scene::Transform>(sc.platform)->position = {6, 0.25f, 0};
    world.get<physics::Collider>(sc.platform)->size = {4, 0.5f, 4};
    world.get<physics::RigidBody>(sc.platform)->motion = physics::MotionType::Kinematic;

    sc.wall = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(sc.wall)->position = {0, 0.9f, -1.0f};
    world.get<physics::Collider>(sc.wall)->size = {4, 1.8f, 0.4f};

    sc.target = world.create<scene::Transform, physics::Collider, UseTarget>();
    world.get<scene::Transform>(sc.target)->position = {0, 1.4f, 2.2f};
    world.get<physics::Collider>(sc.target)->size = {0.8f, 1.6f, 0.8f};
    world.get<UseTarget>(sc.target)->range = 3.5f;

    sc.blocked_target = world.create<scene::Transform, physics::Collider, UseTarget>();
    world.get<scene::Transform>(sc.blocked_target)->position = {0, 1.4f, -2.0f};
    world.get<physics::Collider>(sc.blocked_target)->size = {0.8f, 1.6f, 0.8f};
    world.get<UseTarget>(sc.blocked_target)->range = 4.0f;

    sc.camera = world.create<scene::Transform, CameraRig, CameraDeoccluder>();
    auto* rig = world.get<CameraRig>(sc.camera);
    auto* deoccluder = world.get<CameraDeoccluder>(sc.camera);
    deoccluder->radius = 0.2f;
    deoccluder->skin = 0.05f;
    deoccluder->kinematics = true;

    if (kit == StarterKit::ThirdPerson) {
        sc.character = world.create<scene::Transform, physics::CharacterMotor, physics::Collider,
                                    ThirdPerson, ThirdPersonInput>();
        rig->composer = CameraComposer::Shoulder;
        rig->distance = 4.0f;
        rig->height = 2.0f;
        rig->look_height = 1.5f;
        rig->shoulder = 0.5f;
    } else if (kit == StarterKit::FirstPerson) {
        sc.character = world.create<scene::Transform, physics::CharacterMotor, physics::Collider, FirstPerson>();
        if (const auto* cmd_t = schema::find_type("CharacterCommand")) (void)world.add(sc.character, cmd_t->hash);
        if (const auto* fpi_t = schema::find_type("FirstPersonInput")) (void)world.add(sc.character, fpi_t->hash);
        auto* fp = world.get<FirstPerson>(sc.character);
        fp->view_distance = 0.0f;
        fp->follow_distance = 4.0f;
        fp->crossover_distance = 0.6f;
        fp->use_range = 3.5f;
        rig->composer = CameraComposer::Hybrid;
        rig->damping = 0.08f;
        rig->zoom_enabled = true;
    } else {
        sc.character = world.create<scene::Transform, physics::CharacterMotor, physics::Collider, TopDown>();
        if (const auto* cmd_t = schema::find_type("CharacterCommand")) (void)world.add(sc.character, cmd_t->hash);
        if (const auto* tdi_t = schema::find_type("TopDownInput")) (void)world.add(sc.character, tdi_t->hash);
        world.get<TopDown>(sc.character)->use_range = 3.5f;
        rig->composer = CameraComposer::TopDown;
        rig->look_height = 0.8f;
        world.remove(sc.camera, ecs::type_id<CameraDeoccluder>());
    }
    world.get<physics::CharacterMotor>(sc.character)->statics_only = false;
    world.get<CameraRig>(sc.camera)->target = {sc.character.id()};
    return sc;
}

StarterKitResult run_starter_kit(StarterKit kit) {
    const SingleRun first = execute_once(kit);
    const SingleRun second = execute_once(kit);

    StarterKitResult out{};
    out.kit = kit;
    out.pose_ok = first.pose_ok && second.pose_ok;
    out.camera_ok = first.camera_ok && second.camera_ok;
    out.target_visible = first.target_visible && second.target_visible;
    out.platform_carried = first.platform_carried && second.platform_carried;
    out.completed = first.completed && second.completed;
    out.replay_matched = first.hash != 0 && first.hash == second.hash;
    out.replay_hash = first.hash;
    out.ticks = first.ticks;
    out.tick_us = (first.tick_us + second.tick_us) * 0.5;
    out.final_position = first.final_position;
    out.passed = out.pose_ok && out.camera_ok && out.target_visible &&
                 out.platform_carried && out.completed && out.replay_matched;
    return out;
}

}  // namespace jage::character
