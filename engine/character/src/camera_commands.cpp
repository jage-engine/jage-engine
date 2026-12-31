#include "jage/character/camera.hpp"
#include "jage/character/first_person.hpp"
#include "jage/character/starter_kits.hpp"
#include "jage/character/top_down.hpp"
#include "jage/renderer/extract.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/transform.hpp"

namespace jage::character {
namespace {

bool probe() {
    ecs::World world;
    const auto target = world.create<scene::Transform>();
    const auto camera = world.create<scene::Transform, CameraRig, CameraConfiner>();
    const auto volume = world.create<scene::Transform, CameraBounds>();
    world.get<CameraRig>(camera)->target = {target.id()};
    world.get<CameraConfiner>(camera)->volume = {volume.id()};
    world.get<CameraBounds>(volume)->min = {-2, -2, -2};
    world.get<CameraBounds>(volume)->max = {2, 2, 2};
    renderer::ViewOverride base;
    base.active = true;
    const auto sample = sample_camera({world}, camera, base);
    return sample.has_aim && std::fabs(sample.view.position.x) < 1e-5 &&
           std::fabs(sample.view.position.z + 2.0) < 1e-5;
}

bool samples(std::string_view text, std::uint32_t& out) {
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), out);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && out > 0 && out <= 1'000'000;
}

int bench(std::uint32_t count, bool json) {
    physics::link_physics_components();
    ecs::World world;
    const auto target = world.create<scene::Transform>();
    const auto wall = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(wall)->position = {0, 1, -2};
    world.get<physics::Collider>(wall)->size = {8, 8, 0.4f};
    const auto volume = world.create<scene::Transform, CameraBounds>();
    world.get<CameraBounds>(volume)->min = {-8, -8, -8};
    world.get<CameraBounds>(volume)->max = {8, 8, 8};
    const auto open_camera = world.create<scene::Transform, CameraRig, CameraGroup, CameraConfiner>();
    const auto blocked_camera = world.create<scene::Transform, CameraRig, CameraGroup, CameraConfiner, CameraDeoccluder>();
    for (const auto camera : {open_camera, blocked_camera}) {
        world.get<CameraRig>(camera)->target = {target.id()};
        world.get<CameraGroup>(camera)->members.push_back({{target.id()}, 0.5f, {}});
        world.get<CameraConfiner>(camera)->volume = {volume.id()};
    }
    physics::sync(world);
    renderer::ViewOverride base;
    base.active = true;
    const auto open_pose = sample_camera({world}, open_camera, base);
    const auto blocked_pose = sample_camera({world}, blocked_camera, base);
    if (!blocked_pose.occluded || !(blocked_pose.view.position.z > open_pose.view.position.z)) {
        physics::release(world);
        core::emit(core::Severity::Error, "character", "camera rig benchmark wall: open=" +
                   std::to_string(open_pose.view.position.z) + " blocked=" +
                   std::to_string(blocked_pose.view.position.z) + " occluded=" +
                   std::to_string(blocked_pose.occluded));
        return 3;
    }
    volatile double consumed = 0;
    const auto run = [&](ecs::Entity camera) {
        for (std::uint32_t i = 0; i < 256; ++i) consumed = sample_camera({world}, camera, base).view.position.z;
        std::vector<double> times;
        times.reserve(9);
        for (int round = 0; round < 9; ++round) {
            const auto start = platform::monotonic_ns();
            for (std::uint32_t i = 0; i < count; ++i) consumed = sample_camera({world}, camera, base).view.position.z;
            times.push_back(static_cast<double>(platform::monotonic_ns() - start) / static_cast<double>(count) / 1000.0);
        }
        std::sort(times.begin(), times.end());
        return times[4];
    };
    const double open = run(open_camera);
    const double blocked = run(blocked_camera);
    physics::release(world);
    if (json) core::command_result("{\"samples\":" + std::to_string(count) + ",\"open_us\":" +
                                   std::to_string(open) + ",\"blocked_us\":" + std::to_string(blocked) + "}\n");
    else core::command_result("camera rig median " + std::to_string(open) + " us open, " +
                              std::to_string(blocked) + " us with wall, " + std::to_string(count) + " samples\n");
    (void)consumed;
    return 0;
}

struct FirstPersonReport {
    bool passed = false;
    bool hybrid_cleared_wall = false;
    bool platform_carried = false;
    bool locked_refused = false;
    bool blocked_refused = false;
    std::uint32_t target_uses = 0;
    double tick_us = 0;
};

FirstPersonReport run_first_person_fixture() {
    physics::link_physics_components();
    ecs::World world;
    const auto fx = make_first_person_fixture(world);
    const auto camera = world.create<scene::Transform, CameraRig, CameraDeoccluder>();
    auto* rig = world.get<CameraRig>(camera);
    rig->target = {fx.character.id()};
    rig->composer = CameraComposer::Hybrid;
    rig->damping = 0.08f;
    rig->zoom_enabled = true;
    auto* deoccluder = world.get<CameraDeoccluder>(camera);
    deoccluder->radius = 0.2f;
    deoccluder->skin = 0.05f;
    deoccluder->kinematics = true;

    physics::sync(world);
    auto& tr = *world.get<scene::Transform>(fx.character);
    auto& motor = *world.get<physics::CharacterMotor>(fx.character);
    auto& fp = *world.get<FirstPerson>(fx.character);
    renderer::ViewOverride base{};
    base.active = true;
    constexpr float kDt = 1.0f / 60.0f;

    // 1. Settle, start in follow view behind the wall, then zoom through crossover to first-person and back.
    fp.view_distance = 4.0f;
    bool cleared_wall = true;
    bool saw_follow = false;
    bool saw_fp = false;
    renderer::ViewOverride prev{};
    const auto t0 = platform::monotonic_ns();
    for (int step_idx = 0; step_idx < 16; ++step_idx) {
        FirstPersonControl in{};
        in.view_distance = std::max(0.0f, fp.view_distance + (step_idx < 10 ? -0.5f : 0.5f));
        step_first_person(world, fx.character, tr, motor, fp, &in, {}, kDt);
        const auto s = sample_camera({world, nullptr, nullptr, 16.0f / 9.0f, prev.active ? &prev : nullptr, 0.35f},
                                     camera, base);
        prev = s.view;
        saw_follow |= !s.first_person;
        saw_fp |= s.first_person;
        if (!(s.view.position.z > -0.60)) cleared_wall = false;
    }

    // 2. Return to first-person, activate the clear target, refuse locked and blocked targets.
    fp.view_distance = 0.0f;
    FirstPersonControl use_in{};
    use_in.use = true;
    CharacterUse ev{};
    step_first_person(world, fx.character, tr, motor, fp, &use_in, {}, kDt, &ev);
    const std::uint32_t clear_uses = world.get_read<UseTarget>(fx.target)->uses;

    FirstPersonControl turn_locked{};
    turn_locked.yaw = 90.0f;
    turn_locked.use = true;
    CharacterUse locked_ev{};
    step_first_person(world, fx.character, tr, motor, fp, &turn_locked, {}, kDt, &locked_ev);
    const bool locked_refused = locked_ev.outcome == UseOutcome::Locked &&
                                world.get_read<UseTarget>(fx.locked_target)->uses == 0;

    FirstPersonControl turn_blocked{};
    turn_blocked.yaw = 180.0f;
    turn_blocked.use = true;
    CharacterUse blocked_ev{};
    step_first_person(world, fx.character, tr, motor, fp, &turn_blocked, {}, kDt, &blocked_ev);
    const bool blocked_refused = blocked_ev.outcome == UseOutcome::Blocked &&
                                 world.get_read<UseTarget>(fx.blocked_target)->uses == 0;

    // 3. Place character on the moving platform, move the platform and verify camera tracks carried head.
    tr.position = {6.0f, 0.5f, 0.0f};
    fp.yaw = 0.0f;
    fp.pitch = 0.0f;
    fp.view_distance = 0.0f;
    motor.ground = {};
    physics::sync(world);
    for (int i = 0; i < 4; ++i) step_first_person(world, fx.character, tr, motor, fp, nullptr, {}, kDt);
    const float start_x = tr.position.x;
    for (int i = 0; i < 10; ++i) {
        world.get<scene::Transform>(fx.platform)->position.x += 0.1f;
        physics::sync(world);
        step_first_person(world, fx.character, tr, motor, fp, nullptr, {}, kDt);
    }
    const auto plat_cam = sample_camera({world}, camera, base);
    const bool platform_carried =
        (tr.position.x - start_x) > 0.85f &&
        std::fabs(plat_cam.view.position.x - static_cast<double>(tr.position.x)) < 0.02 &&
        plat_cam.first_person;
    const double tick_us = static_cast<double>(platform::monotonic_ns() - t0) / 33.0 / 1000.0;
    physics::release(world);

    FirstPersonReport out{};
    out.hybrid_cleared_wall = cleared_wall && saw_follow && saw_fp;
    out.platform_carried = platform_carried;
    out.locked_refused = locked_refused;
    out.blocked_refused = blocked_refused;
    out.target_uses = clear_uses;
    out.tick_us = tick_us;
    out.passed = out.hybrid_cleared_wall && out.platform_carried && out.locked_refused &&
                 out.blocked_refused && out.target_uses == 1;
    return out;
}

bool first_person_camera_probe() {
    return run_first_person_fixture().passed;
}

struct TopDownReport {
    bool passed = false;
    bool picked_target = false;
    bool moved_from_camera = false;
    bool platform_carried = false;
    bool blocked_refused = false;
    std::uint32_t target_uses = 0;
    double tick_us = 0;
};

TopDownReport run_top_down_fixture() {
    physics::link_physics_components();
    ecs::World world;
    const auto fx = make_top_down_fixture(world);
    const auto camera = world.create<scene::Transform, CameraRig>();
    auto* rig = world.get<CameraRig>(camera);
    rig->target = {fx.character.id()};
    rig->composer = CameraComposer::TopDown;
    rig->distance = 12.0f;
    rig->pitch = 55.0f;

    physics::sync(world);
    auto& tr = *world.get<scene::Transform>(fx.character);
    auto& motor = *world.get<physics::CharacterMotor>(fx.character);
    auto& td = *world.get<TopDown>(fx.character);
    renderer::ViewOverride base{};
    base.active = true;
    constexpr float kDt = 1.0f / 60.0f;
    constexpr float kAspect = 16.0f / 9.0f;

    const auto t0 = platform::monotonic_ns();
    for (int i = 0; i < 4; ++i) step_top_down(world, fx.character, tr, motor, td, nullptr, {}, kDt);
    const auto cam_sample = sample_camera({world, nullptr, nullptr, kAspect}, camera, base);
    renderer::ExtractedCamera drawn{};
    renderer::apply_view(drawn, cam_sample.view);

    // 1. Pick clear target and blocked target from the overhead camera view.
    const auto vp_clear = renderer::world_to_viewport_point(drawn.camera, drawn.world, kAspect, {0.0f, 0.8f, 2.0f});
    const auto picked_clear = pick_top_down(world, cam_sample.view, kAspect, {vp_clear.x, vp_clear.y}, 0.0f, fx.character);
    TopDownControl use_clear{};
    use_clear.use = true;
    use_clear.target_requested = true;
    use_clear.selected_target = {picked_clear.target.id()};
    CharacterUse clear_ev{};
    step_top_down(world, fx.character, tr, motor, td, &use_clear, {}, kDt, &clear_ev);

    const auto vp_blocked = renderer::world_to_viewport_point(drawn.camera, drawn.world, kAspect, {0.0f, 0.8f, -2.0f});
    const auto picked_blocked = pick_top_down(world, cam_sample.view, kAspect, {vp_blocked.x, vp_blocked.y}, 0.0f, fx.character);
    TopDownControl use_blocked{};
    use_blocked.use = true;
    use_blocked.target_requested = true;
    use_blocked.selected_target = {picked_blocked.target.id()};
    CharacterUse blocked_ev{};
    step_top_down(world, fx.character, tr, motor, td, &use_blocked, {}, kDt, &blocked_ev);

    // 2. Pick ground point from camera and click-to-move towards it.
    const auto vp_ground = renderer::world_to_viewport_point(drawn.camera, drawn.world, kAspect, {-3.5f, 0.0f, 1.5f});
    const auto picked_ground = pick_top_down(world, cam_sample.view, kAspect, {vp_ground.x, vp_ground.y}, 0.0f, fx.character);
    TopDownControl move_in{};
    move_in.move_to = true;
    move_in.target_point = picked_ground.world_point;
    step_top_down(world, fx.character, tr, motor, td, &move_in, {}, kDt);
    TopDownControl idle{};
    for (int i = 0; i < 45; ++i) step_top_down(world, fx.character, tr, motor, td, &idle, {}, kDt);
    const bool moved_from_camera = picked_ground.has_ground && tr.position.x < -1.0f && tr.position.z > 0.6f;

    // 3. Place character on moving support and verify carry.
    tr.position = {6.0f, 0.5f, 0.0f};
    td.has_destination = false;
    motor.ground = {};
    motor.planar_velocity = {};
    motor.vertical_velocity = 0.0f;
    physics::sync(world);
    for (int i = 0; i < 4; ++i) step_top_down(world, fx.character, tr, motor, td, nullptr, {}, kDt);
    const float start_x = tr.position.x;
    for (int i = 0; i < 10; ++i) {
        world.get<scene::Transform>(fx.platform)->position.x += 0.1f;
        physics::sync(world);
        step_top_down(world, fx.character, tr, motor, td, nullptr, {}, kDt);
    }
    const bool platform_carried = (tr.position.x - start_x) > 0.85f;
    const double tick_us = static_cast<double>(platform::monotonic_ns() - t0) / 65.0 / 1000.0;
    const std::uint32_t target_uses = world.get_read<UseTarget>(fx.target)->uses;
    const bool blocked_refused = picked_blocked.target == fx.blocked_target &&
                                 blocked_ev.outcome == UseOutcome::Blocked &&
                                 world.get_read<UseTarget>(fx.blocked_target)->uses == 0;
    physics::release(world);

    TopDownReport out{};
    out.picked_target = picked_clear.target == fx.target;
    out.moved_from_camera = moved_from_camera;
    out.platform_carried = platform_carried;
    out.blocked_refused = blocked_refused;
    out.target_uses = target_uses;
    out.tick_us = tick_us;
    out.passed = out.picked_target && out.moved_from_camera && out.platform_carried &&
                 out.blocked_refused && out.target_uses == 1;
    return out;
}

bool top_down_camera_probe() {
    return run_top_down_fixture().passed;
}

int command(std::span<const std::string_view> args) {
    if (args.empty()) {
        core::command_result(core::usage_text(*core::find_command("camera-rig")));
        return 2;
    }
    if (args[0] == "bench") {
        std::uint32_t count = 10'000;
        bool json = false;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--json") json = true;
            else if (args[i] == "--samples" && i + 1 < args.size() && samples(args[++i], count)) {}
            else return 2;
        }
        return bench(count, json);
    }
    if (args[0] == "first-person") {
        bool json = false;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--json") json = true;
            else return 2;
        }
        const FirstPersonReport r = run_first_person_fixture();
        if (json) {
            core::command_result(
                std::string("{\"passed\":") + (r.passed ? "true" : "false") +
                ",\"hybrid_cleared_wall\":" + (r.hybrid_cleared_wall ? "true" : "false") +
                ",\"platform_carried\":" + (r.platform_carried ? "true" : "false") +
                ",\"target_uses\":" + std::to_string(r.target_uses) +
                ",\"locked_refused\":" + (r.locked_refused ? "true" : "false") +
                ",\"blocked_refused\":" + (r.blocked_refused ? "true" : "false") +
                ",\"tick_us\":" + std::to_string(r.tick_us) + "}\n");
        } else {
            core::command_result(
                std::string("first-person fixture ") + (r.passed ? "passed" : "failed") +
                ": wall_clear=" + (r.hybrid_cleared_wall ? "yes" : "no") +
                ", platform=" + (r.platform_carried ? "yes" : "no") +
                ", uses=" + std::to_string(r.target_uses) +
                ", tick_us=" + std::to_string(r.tick_us) + "\n");
        }
        return r.passed ? 0 : 1;
    }
    if (args[0] == "top-down") {
        bool json = false;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--json") json = true;
            else return 2;
        }
        const TopDownReport r = run_top_down_fixture();
        if (json) {
            core::command_result(
                std::string("{\"passed\":") + (r.passed ? "true" : "false") +
                ",\"picked_target\":" + (r.picked_target ? "true" : "false") +
                ",\"moved_from_camera\":" + (r.moved_from_camera ? "true" : "false") +
                ",\"platform_carried\":" + (r.platform_carried ? "true" : "false") +
                ",\"blocked_refused\":" + (r.blocked_refused ? "true" : "false") +
                ",\"target_uses\":" + std::to_string(r.target_uses) +
                ",\"tick_us\":" + std::to_string(r.tick_us) + "}\n");
        } else {
            core::command_result(
                std::string("top-down fixture ") + (r.passed ? "passed" : "failed") +
                ": pick=" + (r.picked_target ? "yes" : "no") +
                ", move=" + (r.moved_from_camera ? "yes" : "no") +
                ", platform=" + (r.platform_carried ? "yes" : "no") +
                ", blocked=" + (r.blocked_refused ? "yes" : "no") +
                ", uses=" + std::to_string(r.target_uses) +
                ", tick_us=" + std::to_string(r.tick_us) + "\n");
        }
        return r.passed ? 0 : 1;
    }
    if (args[0] == "kits") {
        bool json = false;
        std::string_view select = "all";
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--json") json = true;
            else if (args[i] == "--kit" && i + 1 < args.size()) select = args[++i];
            else return 2;
        }
        std::vector<StarterKit> selected;
        if (select == "all") {
            selected = {StarterKit::ThirdPerson, StarterKit::FirstPerson, StarterKit::TopDown};
        } else {
            StarterKit one{};
            if (!parse_starter_kit(select, one)) return 2;
            selected.push_back(one);
        }
        bool all_passed = true;
        std::string out = json ? "{\"kits\":[" : "";
        for (std::size_t i = 0; i < selected.size(); ++i) {
            const StarterKitResult r = run_starter_kit(selected[i]);
            all_passed = all_passed && r.passed;
            char hex[32];
            std::snprintf(hex, sizeof(hex), "0x%016llx", static_cast<unsigned long long>(r.replay_hash));
            if (json) {
                if (i > 0) out += ",";
                out += std::string("{\"kit\":\"") + std::string(starter_kit_name(r.kit)) +
                       "\",\"passed\":" + (r.passed ? "true" : "false") +
                       ",\"pose_ok\":" + (r.pose_ok ? "true" : "false") +
                       ",\"camera_ok\":" + (r.camera_ok ? "true" : "false") +
                       ",\"target_visible\":" + (r.target_visible ? "true" : "false") +
                       ",\"platform_carried\":" + (r.platform_carried ? "true" : "false") +
                       ",\"completed\":" + (r.completed ? "true" : "false") +
                       ",\"replay_matched\":" + (r.replay_matched ? "true" : "false") +
                       ",\"replay_hash\":\"" + hex +
                       "\",\"ticks\":" + std::to_string(r.ticks) +
                       ",\"tick_us\":" + std::to_string(r.tick_us) + "}";
            } else {
                out += std::string(starter_kit_name(r.kit)) + ": " + (r.passed ? "passed" : "failed") +
                       " hash=" + hex + " ticks=" + std::to_string(r.ticks) +
                       " tick_us=" + std::to_string(r.tick_us) + "\n";
            }
        }
        if (json) out += std::string("],\"passed\":") + (all_passed ? "true" : "false") + "}\n";
        core::command_result(out);
        return all_passed ? 0 : 1;
    }
    core::command_result(core::usage_text(*core::find_command("camera-rig")));
    return 2;
}

JAGE_TEST_SCENE_PROBE("camera", "character", &probe);
JAGE_TEST_SCENE_PROBE("first-person-camera", "character", &first_person_camera_probe);
JAGE_TEST_SCENE_PROBE("top-down-camera", "character", &top_down_camera_probe);
JAGE_COMMAND("camera-rig", "character", "Measure composed camera rigs and run character starter-kit fixtures",
             "bench [--samples N] [--json] | first-person [--json] | top-down [--json] | kits [--kit all|third-person|first-person|top-down] [--json]", &command, None,
             {.values = "samples kit", .flags = "json"});

}  // namespace
}  // namespace jage::character
