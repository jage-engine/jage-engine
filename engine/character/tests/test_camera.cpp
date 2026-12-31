#include <cmath>
#include <cstdio>
#include <vector>

#include "jage/character/camera.hpp"
#include "jage/character/first_person.hpp"
#include "jage/character/top_down.hpp"
#include "jage/character/third_person.hpp"
#include "jage/physics/physics.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/camera_fade.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace {
namespace c = jage::character;
namespace e = jage::ecs;
namespace p = jage::physics;
namespace r = jage::renderer;
namespace s = jage::scene;

c::CameraContext context(e::World& world, float aspect = 16.0f / 9.0f) {
    return {world, nullptr, nullptr, aspect};
}

r::ViewOverride view(jage::schema::Vec3d position = {0, 0, 10}) {
    r::ViewOverride result;
    result.active = true;
    result.position = position;
    return result;
}

JAGE_TEST(camera, rig_components_are_scene_and_managed_schema_types) {
    for (const auto* name : {"FreeCamera", "CameraFade", "CameraRig", "CameraGroup", "CameraDeoccluder", "CameraBounds", "CameraConfiner",
                             "CameraBlend", "CameraState", "CameraImpulse"}) {
        const auto* type = jage::schema::find_type(name);
        JAGE_CHECK(type && type->is_component);
    }
}

JAGE_TEST(camera, flight_detaches_from_the_follow_target_and_near_fades_change_only_draws) {
    e::World world;
    r::link_renderer_components();
    const auto body = world.create<s::Transform, r::MeshRenderer, r::RendererUserValue, r::CameraFade>();
    world.get<r::MeshRenderer>(body)->mesh.id = 1;
    world.get<r::RendererUserValue>(body)->value = 0x1200u;
    const auto neighbour = world.create<s::Transform, r::MeshRenderer>();
    world.get<r::MeshRenderer>(neighbour)->mesh.id = 1;
    const auto camera = world.create<s::Transform, c::CameraRig, c::FreeCamera, c::CameraDeoccluder>();
    world.get<c::CameraRig>(camera)->target = {body.id()};
    auto& flight = *world.get<c::FreeCamera>(camera);
    flight = {true, {0, 1, 0.65f}, 90, 0};
    const auto hash = e::world_hash(world);
    const auto sample = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(!sample.has_aim && std::abs(sample.view.position.z - 0.65) < 1e-5);
    JAGE_CHECK(r::rotate(sample.view.rotation, {0, 0, -1}).x > 0.99f);
    r::Extractor extractor;
    r::ExtractedCamera eye;
    std::vector<r::ExtractedInstance> draws;
    std::vector<r::ExtractedLight> lights;
    std::vector<std::uint32_t> changed;
    const auto fade = [&](float distance) {
        (void)extractor.extract(world, draws, lights, eye);
        if (draws.size() != 2 || extractor.fade_indices.size() != 1) return 0u;
        r::camera_fades(world, {0, 1, distance}, draws, extractor.fade_indices, changed);
        const auto i = extractor.fade_indices.front();
        JAGE_CHECK(draws[i].entity == body && draws[1 - i].user_value == 0);
        return draws[i].user_value;
    };
    JAGE_CHECK(fade(0) == 0x80001200u);
    const auto middle = fade(0.65f) & 255u;
    JAGE_CHECK(middle >= 127u && middle <= 128u);
    JAGE_CHECK(fade(2) == 0x1200u && changed.size() == 2);
    JAGE_CHECK(e::world_hash(world) == hash);
    flight.enabled = false;
    JAGE_CHECK(c::sample_camera(context(world), camera, view()).has_aim);
}

JAGE_TEST(camera, composers_follow_shoulder_and_orbit_without_writing_the_world) {
    e::World world;
    const auto target = world.create<s::Transform>();
    const auto camera = world.create<s::Transform, c::CameraRig>();
    auto* rig = world.get<c::CameraRig>(camera);
    rig->target = {target.id()};
    const auto before = e::world_hash(world);
    const auto follow = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(std::fabs(follow.view.position.x) < 1e-5 && std::fabs(follow.view.position.z + 4) < 1e-5);
    rig->composer = c::CameraComposer::Orbit;
    rig->yaw = 90;
    const auto orbit = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(std::fabs(orbit.view.position.x + 4) < 1e-4 && std::fabs(orbit.view.position.z) < 1e-4);
    rig->composer = c::CameraComposer::Shoulder;
    rig->yaw = 0;
    const auto shoulder = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(std::fabs(shoulder.view.position.x + 0.5) < 1e-4 && std::fabs(shoulder.view.position.z + 4) < 1e-4);
    JAGE_CHECK(std::fabs(shoulder.aim.x + 0.5) < 1e-4 && std::fabs(shoulder.aim.z) < 1e-4);
    rig->yaw = 90;
    const auto turned = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(std::fabs(turned.view.position.x + 4) < 1e-4 && std::fabs(turned.view.position.z - 0.5) < 1e-4);
    rig->composer = c::CameraComposer::Fixed;
    const auto fixed = c::sample_camera(context(world), camera, view({2, 3, 7}));
    JAGE_CHECK(fixed.view.position.x == 2 && fixed.view.position.y == 3 && fixed.view.position.z == 7);
    rig->composer = c::CameraComposer::Follow;
    rig->yaw = 0;
    JAGE_CHECK(e::world_hash(world) == before);
}

JAGE_TEST(camera, the_follow_aim_lowers_with_a_crouched_third_person_target) {
    e::World world;
    const auto body = world.create<s::Transform, p::CharacterMotor, c::ThirdPerson>();
    const auto camera = world.create<s::Transform, c::CameraRig>();
    auto* rig = world.get<c::CameraRig>(camera);
    rig->target = {body.id()};
    rig->look_height = 1.5f;
    const float standing = world.get_read<p::CharacterMotor>(body)->height;
    auto& state = *world.get<c::ThirdPerson>(body);
    const auto aim = [&] { return c::sample_camera(context(world), camera, view()).aim.y; };
    state.height = standing;
    JAGE_CHECK(std::abs(aim() - 1.5) < 1e-6);
    state.height = state.crouch_height;
    JAGE_CHECK(std::abs(aim() - 1.5 * static_cast<double>(state.crouch_height / standing)) < 1e-5);
    state.traversal = c::TraversalKind::Vault;
    JAGE_CHECK(std::abs(aim() - 1.5) < 1e-6);
}

JAGE_TEST(camera, deoccluder_places_the_camera_on_the_target_side_of_a_wall) {
    p::link_physics_components();
    e::World world;
    const auto target = world.create<s::Transform, p::Collider>();
    world.get<p::Collider>(target)->size = {1, 2, 1};
    const auto wall = world.create<s::Transform, p::Collider>();
    world.get<s::Transform>(wall)->position = {0, 1, -2};
    world.get<p::Collider>(wall)->size = {8, 8, 0.4f};
    const auto camera = world.create<s::Transform, c::CameraRig, c::CameraDeoccluder>();
    world.get<c::CameraRig>(camera)->target = {target.id()};
    p::sync(world);
    const auto initial = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(initial.occluded);
    JAGE_CHECK(initial.view.position.z > -1.8 && initial.view.position.z < -0.5);
    JAGE_CHECK(c::camera_clear(context(world), initial, *world.get_read<c::CameraDeoccluder>(camera)));
    auto earlier = view({5, 2, -4});
    auto smoothed_context = context(world);
    smoothed_context.previous = &earlier;
    smoothed_context.weight = 0.5f;
    const auto smoothed = c::sample_camera(smoothed_context, camera, view());
    JAGE_CHECK(smoothed.occluded && smoothed.view.position.z > -1.8 && smoothed.view.position.z < -0.5);
    p::release(world);
}

JAGE_TEST(camera, deoccluder_keeps_the_eye_on_the_target_side_when_the_aim_touches_a_slab) {
    p::link_physics_components();
    e::World world;
    const auto target = world.create<s::Transform>();
    const auto slab = world.create<s::Transform, p::Collider>();
    world.get<s::Transform>(slab)->position = {0, 1.65f, 0.5f};
    world.get<p::Collider>(slab)->size = {2, 0.1f, 2};
    const auto wall = world.create<s::Transform, p::Collider>();
    world.get<s::Transform>(wall)->position = {0, 1, -2};
    world.get<p::Collider>(wall)->size = {8, 8, 0.4f};
    const auto camera = world.create<s::Transform, c::CameraRig, c::CameraDeoccluder>();
    world.get<c::CameraRig>(camera)->target = {target.id()};
    p::sync(world);
    const auto sample = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(sample.occluded);
    JAGE_CHECK(sample.view.position.z > -1.8 && sample.view.position.y < 1.6);
    p::release(world);
}

// A solid pack on his back does not pull a character's camera in, also when the target is a point on him.
JAGE_TEST(camera, deoccluder_passes_what_hangs_below_the_character_it_looks_at) {
    p::link_physics_components();
    e::World world;
    const auto figure = world.create<s::Transform, p::CharacterMotor>(), point = world.create<s::Transform>();
    JAGE_CHECK(e::set_parent(world, point, figure));
    const auto body = world.create<s::Transform, p::Collider>();
    world.get<s::Transform>(body)->position = {0, 1.5f, -0.8f};
    world.get<p::Collider>(body)->size = {2, 3, 0.3f};
    const auto camera = world.create<s::Transform, c::CameraRig, c::CameraDeoccluder>();
    for (const auto target : {figure, point}) {
        world.get<c::CameraRig>(camera)->target = {target.id()};
        p::sync(world);
        const auto beside = c::sample_camera(context(world), camera, view());
        JAGE_CHECK(beside.occluded);
        JAGE_CHECK(e::set_parent(world, body, figure));
        p::sync(world);
        const auto sample = c::sample_camera(context(world), camera, view());
        std::printf("    %.3f m behind him, %.3f m where the pack is another's\n", -sample.view.position.z, -beside.view.position.z);
        JAGE_CHECK(!sample.occluded && sample.view.position.z < -3.9);
        JAGE_CHECK(e::detach(world, body));
    }
    p::release(world);
}

JAGE_TEST(camera, deoccluder_sees_kinematic_bodies_when_asked) {
    p::link_physics_components();
    e::World world;
    const auto target = world.create<s::Transform>();
    const auto door = world.create<s::Transform, p::Collider, p::RigidBody>();
    world.get<s::Transform>(door)->position = {0, 1, -2};
    world.get<p::Collider>(door)->size = {8, 8, 0.4f};
    world.get<p::RigidBody>(door)->motion = p::MotionType::Kinematic;
    const auto camera = world.create<s::Transform, c::CameraRig, c::CameraDeoccluder>();
    world.get<c::CameraRig>(camera)->target = {target.id()};
    p::sync(world);
    const auto statics = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(!statics.occluded && statics.view.position.z < -3.9);
    world.get<c::CameraDeoccluder>(camera)->kinematics = true;
    const auto kinematics = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(kinematics.occluded && kinematics.view.position.z > -1.8);
    p::release(world);
}

JAGE_TEST(camera, confiner_keeps_the_view_inside_a_rotated_volume) {
    e::World world;
    const auto volume = world.create<s::Transform, c::CameraBounds>();
    world.get<s::Transform>(volume)->rotation = r::quat_from_euler_degrees(0, 45, 0);
    world.get<c::CameraBounds>(volume)->min = {-2, -2, -2};
    world.get<c::CameraBounds>(volume)->max = {2, 2, 2};
    const auto camera = world.create<s::Transform, c::CameraConfiner>();
    world.get<c::CameraConfiner>(camera)->volume = {volume.id()};
    const auto result = c::sample_camera(context(world), camera, view({10, 0, 10}));
    const auto local = s::world_matrix(world, volume).inverse().transform_point(
        {static_cast<float>(result.view.position.x), static_cast<float>(result.view.position.y),
         static_cast<float>(result.view.position.z)});
    JAGE_CHECK(std::fabs(local.x) <= 2.0001f && std::fabs(local.y) <= 2.0001f && std::fabs(local.z) <= 2.0001f);
}

JAGE_TEST(camera, group_framing_keeps_every_member_and_radius_inside_the_viewport) {
    e::World world;
    const auto camera = world.create<s::Transform, c::CameraGroup>();
    std::vector<e::Entity> members;
    for (int i = 0; i < 12; ++i) {
        const auto member = world.create<s::Transform>();
        world.get<s::Transform>(member)->position.x = static_cast<float>(i) - 5.5f;
        world.get<c::CameraGroup>(camera)->members.push_back({{member.id()}, 0.5f, {}});
        members.push_back(member);
    }
    const auto sample = c::sample_camera(context(world), camera, view());
    r::ExtractedCamera drawn;
    r::apply_view(drawn, sample.view);
    for (const auto entity : members) {
        const auto point = world.get_read<s::Transform>(entity)->position;
        const auto projected = r::world_to_viewport_point(drawn.camera, drawn.world, 16.0f / 9.0f, point);
        JAGE_CHECK(projected.x > 0.1f && projected.x < 0.9f && projected.y > 0.1f && projected.y < 0.9f);
    }
}

// Bug: a group framed each member's origin, a figure's feet, so heads stood outside the picture
JAGE_TEST(camera, group_framing_shows_a_figure_from_feet_to_head_and_a_set_sphere_where_it_is_set) {
    e::World world;
    const auto camera = world.create<s::Transform, c::CameraGroup>();
    std::vector<e::Entity> figures;
    for (const float x : {-0.4f, 0.4f}) {
        const auto figure = world.create<s::Transform, p::CharacterMotor>();
        world.get<s::Transform>(figure)->position.x = x;
        world.get<c::CameraGroup>(camera)->members.push_back({{figure.id()}, 0.5f, {}});
        figures.push_back(figure);
    }
    const auto sample = c::sample_camera(context(world), camera, view());
    r::ExtractedCamera drawn;
    r::apply_view(drawn, sample.view);
    for (const auto figure : figures) {
        const float height = world.get_read<p::CharacterMotor>(figure)->height;
        for (const float y : {0.0f, height}) {
            jage::schema::Vec3 point = world.get_read<s::Transform>(figure)->position;
            point.y += y;
            const auto projected = r::world_to_viewport_point(drawn.camera, drawn.world, 16.0f / 9.0f, point);
            JAGE_CHECK(projected.x > 0.1f && projected.x < 0.9f && projected.y > 0.099f && projected.y < 0.901f);
        }
    }
    // a crouch shortens the swept capsule in one tick and the picture stays: the motor keeps the standing height. The height is in
    // metres of the world, so a figure drawn at half its size is framed as tall as its motor says
    const auto shot = [](float state_height, float scale) {
        e::World w;
        const auto rig = w.create<s::Transform, c::CameraGroup>();
        for (const float x : {-0.4f, 0.4f}) {
            const auto figure = w.create<s::Transform, p::CharacterMotor, c::ThirdPerson>();
            w.get<s::Transform>(figure)->position.x = x;
            w.get<s::Transform>(figure)->scale = {scale, scale, scale};
            w.get<c::ThirdPerson>(figure)->height = state_height;
            w.get<c::ThirdPerson>(figure)->crouched = state_height < 1.5f;
            w.get<c::CameraGroup>(rig)->members.push_back({{figure.id()}, 0.5f, {}});
        }
        return c::sample_camera(context(w), rig, view()).view.position;
    };
    const auto same = [](jage::schema::Vec3d a, jage::schema::Vec3d b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
    JAGE_CHECK(same(shot(1.15f, 1), sample.view.position) && same(shot(p::CharacterMotor{}.height, 0.5f), sample.view.position));
    // a member without a figure's body and with no offset is framed at its origin as before, and one with an offset where the offset is
    const auto pose = [](jage::schema::Vec3 at, jage::schema::Vec3 offset) {
        e::World w;
        const auto rig = w.create<s::Transform, c::CameraGroup>();
        for (const float side : {-1.0f, 1.0f}) {
            const auto member = w.create<s::Transform>();
            w.get<s::Transform>(member)->position = {at.x + 2 * side, at.y, at.z};
            w.get<c::CameraGroup>(rig)->members.push_back({{member.id()}, 1.0f, offset});
        }
        return c::sample_camera(context(w), rig, view()).view.position;
    };
    const auto lifted = pose({0, 1.5f, 0}, {}), set = pose({0, 0, 0}, {0, 1.5f, 0}), ground = pose({0, 0, 0}, {});
    JAGE_CHECK(lifted.x == set.x && lifted.y == set.y && lifted.z == set.z && set.y != ground.y);
}

JAGE_TEST(camera, first_person_and_hybrid_composers_sync_look_and_preserve_world_hash) {
    e::World world;
    const auto target = world.create<s::Transform, p::CharacterMotor, c::FirstPerson>();
    auto* fp = world.get<c::FirstPerson>(target);
    fp->yaw = 90.0f;
    fp->pitch = 15.0f;
    fp->view_distance = 0.0f;
    fp->crossover_distance = 0.6f;
    const auto camera = world.create<s::Transform, c::CameraRig>();
    auto* rig = world.get<c::CameraRig>(camera);
    rig->target = {target.id()};
    rig->composer = c::CameraComposer::Hybrid;
    rig->zoom_enabled = true;
    rig->min_distance = 0.0f;
    rig->max_distance = 8.0f;
    rig->crossover_distance = 0.6f;
    rig->distance = 4.0f;
    JAGE_CHECK(c::effective_composer(*rig) == c::CameraComposer::Orbit && !c::is_first_person(*rig));
    c::zoom_camera(*rig, 8.0f);
    JAGE_CHECK(c::effective_composer(*rig) == c::CameraComposer::FirstPerson && c::is_first_person(*rig));
    JAGE_CHECK(rig->composer == c::CameraComposer::Hybrid);

    const auto hash = e::world_hash(world);
    const auto fp_sample = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(fp_sample.first_person && !fp_sample.has_aim);
    JAGE_CHECK(std::fabs(fp_sample.view.position.y - 1.6) < 1e-4);
    const auto fp_dir = r::rotate(fp_sample.view.rotation, {0, 0, -1});
    JAGE_CHECK(fp_dir.x > 0.9f && fp_dir.y > 0.2f && e::world_hash(world) == hash);

    // Zooming out past crossover preserves gaze direction continuously without flipping pitch.
    fp->view_distance = 3.0f;
    const auto hash_after_zoom = e::world_hash(world);
    const auto follow_sample = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(!follow_sample.first_person && follow_sample.has_aim);
    const auto follow_dir = r::rotate(follow_sample.view.rotation, {0, 0, -1});
    JAGE_CHECK(std::fabs(fp_dir.x - follow_dir.x) < 1e-3f && std::fabs(fp_dir.y - follow_dir.y) < 1e-3f &&
               std::fabs(fp_dir.z - follow_dir.z) < 1e-3f);
    JAGE_CHECK(e::world_hash(world) == hash_after_zoom);

    // Live look overrides rendered orientation smoothly above fixed tick rate without writing ECS state.
    c::CameraContext live_ctx = context(world);
    live_ctx.has_live_look = true;
    live_ctx.live_yaw = 180.0f;
    live_ctx.live_pitch = -10.0f;
    const auto live_sample = c::sample_camera(live_ctx, camera, view());
    const auto live_dir = r::rotate(live_sample.view.rotation, {0, 0, -1});
    JAGE_CHECK(live_dir.z < -0.9f && live_dir.y < -0.1f && e::world_hash(world) == hash_after_zoom);
}

JAGE_TEST(camera, hybrid_transition_between_follow_and_first_person_never_crosses_a_wall) {
    p::link_physics_components();
    e::World world;
    const auto fx = c::make_first_person_fixture(world);
    const auto camera = world.create<s::Transform, c::CameraRig, c::CameraDeoccluder>();
    auto* rig = world.get<c::CameraRig>(camera);
    rig->target = {fx.character.id()};
    rig->composer = c::CameraComposer::Hybrid;
    rig->damping = 0.1f;
    auto* deoccluder = world.get<c::CameraDeoccluder>(camera);
    deoccluder->radius = 0.2f;
    deoccluder->skin = 0.05f;
    deoccluder->kinematics = true;
    p::sync(world);

    auto& fp = *world.get<c::FirstPerson>(fx.character);
    // Wall front face sits at z = -0.6; every sample in follow, crossover and first-person stays in front of it.
    r::ViewOverride prev{};
    int occluded_follow_steps = 0;
    for (const float dist : {4.0f, 2.5f, 1.2f, 0.7f, 0.5f, 0.0f, 0.7f, 2.0f, 4.0f}) {
        fp.view_distance = dist;
        const c::CameraContext ctx{world, nullptr, nullptr, 16.0f / 9.0f, prev.active ? &prev : nullptr, 0.4f};
        const auto s = c::sample_camera(ctx, camera, view());
        JAGE_CHECK(s.view.position.z > -0.60);
        JAGE_CHECK(s.first_person == (dist <= fp.crossover_distance));
        if (!s.first_person && s.occluded) ++occluded_follow_steps;
        prev = s.view;
    }
    JAGE_CHECK(occluded_follow_steps >= 4);

    // Moving platform carries the character: first-person eye tracks the carried head with zero lag.
    auto& tr = *world.get<s::Transform>(fx.character);
    auto& motor = *world.get<p::CharacterMotor>(fx.character);
    tr.position = {6.0f, 0.5f, 0.0f};
    fp.view_distance = 0.0f;
    motor.ground = {};
    p::sync(world);
    for (int i = 0; i < 4; ++i) c::step_first_person(world, fx.character, tr, motor, fp, nullptr, {}, 1.0f / 60.0f);
    world.get<s::Transform>(fx.platform)->position.x += 1.0f;
    p::sync(world);
    c::step_first_person(world, fx.character, tr, motor, fp, nullptr, {}, 1.0f / 60.0f);
    const c::CameraContext damped_ctx{world, nullptr, nullptr, 16.0f / 9.0f, &prev, 0.1f};
    const auto riding = c::sample_camera(damped_ctx, camera, view());
    JAGE_CHECK(riding.first_person && std::fabs(riding.view.position.x - static_cast<double>(tr.position.x)) < 1e-4);

    // A low overhang above the character clamps the first-person eye below it.
    const auto ceiling = world.create<s::Transform, p::Collider>();
    world.get<s::Transform>(ceiling)->position = {tr.position.x, tr.position.y + 1.45f, tr.position.z};
    world.get<p::Collider>(ceiling)->size = {2.0f, 0.2f, 2.0f};
    p::sync(world);
    const auto under = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(under.first_person && under.occluded && under.view.position.y < static_cast<double>(tr.position.y + 1.35f));
    p::release(world);
}


JAGE_TEST(camera, top_down_composer_frames_overhead_and_picks_targets_and_raised_floors) {
    p::link_physics_components();
    e::World world;
    const auto fx = c::make_top_down_fixture(world);
    // Add a raised floor terrace at y = 2.0 m to verify pick_top_down keeps physics hits over ground_y = 0.
    const auto terrace = world.create<s::Transform, p::Collider>();
    world.get<s::Transform>(terrace)->position = {-3.0f, 1.5f, 2.0f};
    world.get<p::Collider>(terrace)->size = {3.0f, 1.0f, 3.0f};

    const auto camera = world.create<s::Transform, c::CameraRig>();
    auto* rig = world.get<c::CameraRig>(camera);
    rig->target = {fx.character.id()};
    rig->composer = c::CameraComposer::TopDown;
    rig->distance = 12.0f;
    rig->pitch = 55.0f;
    p::sync(world);

    const auto hash = e::world_hash(world);
    const auto sample = c::sample_camera(context(world), camera, view());
    JAGE_CHECK(sample.has_aim && !sample.first_person);
    JAGE_CHECK(sample.view.position.y > 9.0 && sample.view.position.z < -5.0);
    JAGE_CHECK(e::world_hash(world) == hash);

    r::ExtractedCamera drawn{};
    r::apply_view(drawn, sample.view);
    constexpr float kAspect = 16.0f / 9.0f;
    const auto vp_t = r::world_to_viewport_point(drawn.camera, drawn.world, kAspect, {0.0f, 0.8f, 2.0f});
    const auto pick_t = c::pick_top_down(world, sample.view, kAspect, {vp_t.x, vp_t.y}, 0.0f, fx.character);
    JAGE_CHECK(pick_t.target == fx.target && pick_t.has_ground);

    const auto vp_raised = r::world_to_viewport_point(drawn.camera, drawn.world, kAspect, {-3.0f, 2.0f, 2.0f});
    const auto pick_raised = c::pick_top_down(world, sample.view, kAspect, {vp_raised.x, vp_raised.y}, 0.0f, fx.character);
    JAGE_CHECK(!pick_raised.target.valid() && pick_raised.has_ground);
    JAGE_CHECK(std::fabs(pick_raised.ground_point.y - 2.0f) < 0.05f &&
               std::fabs(pick_raised.ground_point.x - (-3.0f)) < 0.15f &&
               std::fabs(pick_raised.ground_point.z - 2.0f) < 0.15f);

    // a solid shield that hangs below the character is not what a click on the ground behind it finds
    const auto shield = world.create<s::Transform, p::Collider>();
    world.get<s::Transform>(shield)->position = {3.5f, 0.6f, -1.8f};
    world.get<p::Collider>(shield)->size = {1, 0.2f, 1};
    JAGE_CHECK(e::set_parent(world, shield, fx.character));
    p::sync(world);
    const auto vp_g = r::world_to_viewport_point(drawn.camera, drawn.world, kAspect, {3.5f, 0.0f, -1.5f});
    const auto pick_g = c::pick_top_down(world, sample.view, kAspect, {vp_g.x, vp_g.y}, 0.0f, fx.character);
    JAGE_CHECK(!pick_g.target.valid() && pick_g.has_ground);
    JAGE_CHECK(std::fabs(pick_g.ground_point.x - 3.5f) < 0.15f && std::fabs(pick_g.ground_point.z - (-1.5f)) < 0.15f);
    p::release(world);
}

}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
