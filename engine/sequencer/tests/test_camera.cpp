#include "jage/sequencer/camera.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "jage/character/camera.hpp"
#include "jage/physics/physics.hpp"

#include "jage/renderer/extract.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/sequencer/player.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace jage;
namespace seq = jage::sequencer;

JAGE_TEST(camera, the_scene_can_store_camera_rigs_by_name) {
    for (const auto name : {"VirtualCamera", "CameraDolly", "CameraLookAt", "CameraNoise"}) {
        const auto* type = schema::find_type(name);
        JAGE_CHECK(type && type->is_component);
    }
    const auto* camera = schema::find_type("VirtualCamera");
    if (!camera) return;
    bool fov = false;
    for (const auto& field : camera->fields)
        if (field.name == "fov") fov = field.kind == schema::Kind::F32;
    JAGE_CHECK(fov);
    const seq::VirtualCamera defaults;
    JAGE_CHECK(defaults.fov == 60 && defaults.near_plane > 0 && defaults.far_plane > defaults.near_plane);
}

JAGE_TEST(camera, dolly_look_at_noise_and_reverse_scrubbing_are_functions_of_time) {
    ecs::World world;
    const auto rail = world.create<spline::Spline, scene::Transform>();
    auto* spline = world.get<spline::Spline>(rail);
    spline->points = {{1, 0, 0}, {3, 0, -4}, {8, 3, -6}};
    const auto curve = spline::Curve::from(*spline);
    const auto frame = spline::frame_at(curve, spline::build_frame_table(curve), 2.125);
    const auto camera = world.create<scene::Transform, seq::VirtualCamera, seq::CameraDolly>();
    auto* dolly = world.get<seq::CameraDolly>(camera);
    dolly->spline.id = rail.id();
    dolly->distance = 2.125;
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    stage.advance(0, 0);
    const auto view = stage.view(base);
    JAGE_CHECK(view.active && view.position.x == frame.position.x && view.position.y == frame.position.y && view.position.z == frame.position.z);
    const auto rotation = spline::frame_quat(frame);
    JAGE_CHECK(view.rotation.x == rotation.x && view.rotation.w == rotation.w);
    world.add(camera, ecs::type_id<seq::CameraLookAt>());
    world.get<seq::CameraLookAt>(camera)->point = {frame.position.x + 1, frame.position.y, frame.position.z};
    const auto aim = renderer::rotate(stage.view(base).rotation, {0, 0, -1});
    JAGE_CHECK(aim.x > 0.999f);
    world.add(camera, ecs::type_id<seq::CameraNoise>());
    world.get<seq::CameraNoise>(camera)->position_amplitude = {1, 1, 1};
    const auto before = ecs::world_hash(world);
    seq::Settings settings;
    settings.bindings.push_back({"shot", camera});
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":30,
        "bindings":[{"name":"shot","kind":"runtime"}],"tracks":[{"id":1,"type":"camera",
        "clips":[{"start_ns":0,"end_ns":1000000000,"camera":"shot"}]}]})", "camera.sequence.json", doc, error));
    const auto h = stage.play(doc, settings);
    JAGE_CHECK(stage.seek(h, 300000000));
    const auto once = stage.view(base);
    JAGE_CHECK(stage.seek(h, 500000000) && stage.view(base).position.x != once.position.x);
    JAGE_CHECK(stage.seek(h, 300000000));
    const auto again = stage.view(base);
    JAGE_CHECK(again.position.x == once.position.x && again.position.z == once.position.z);
    JAGE_CHECK(ecs::world_hash(world) == before && stage.stop(h));
}

JAGE_TEST(camera, shot_edges_lens_keys_and_letterbox_blend_into_a_moving_camera) {
    ecs::World world;
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    base.valid = true;
    base.camera.layers = 5;
    base.camera.fov = 70;
    JAGE_CHECK(!stage.view(base).active);
    const auto one = world.create<scene::Transform, seq::VirtualCamera>();
    const auto two = world.create<scene::Transform, seq::VirtualCamera>();
    world.get<scene::Transform>(one)->position.x = 2;
    world.get<scene::Transform>(two)->position.x = 10;
    world.get<seq::VirtualCamera>(two)->priority = 2;
    (void)scene::TransformSystem{}.update(world);
    stage.advance(0, 0);
    JAGE_CHECK(stage.world_matrix(two).m[12] == 10);
    JAGE_CHECK(stage.view(base).active);
    JAGE_CHECK(stage.view(base).position.x == 10);
    seq::Settings settings;
    settings.bindings = {{"one", one}, {"two", two}};
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":30,
        "letterbox":{"aspect":2.0,"fade_in_ns":20},"camera":{"blend_in_ns":10,"blend_out_ns":20,"listener":"camera"},
        "bindings":[{"name":"one","kind":"runtime"},{"name":"two","kind":"runtime"}],
        "tracks":[{"id":1,"type":"camera","clips":[
        {"start_ns":0,"end_ns":40,"camera":"one","fov":[{"t":0,"v":40},{"t":40,"v":60}],"focus_distance":[{"t":0,"v":4}]},
        {"start_ns":20,"end_ns":60,"camera":"two"},{"start_ns":60,"end_ns":100,"camera":"one"}]}]})",
        "shots.sequence.json", doc, error));
    JAGE_CHECK(doc.issues.empty());
    const auto h = stage.play(doc, settings);
    JAGE_CHECK(h.valid() && !stage.view(base).active);
    stage.advance(10, 10);
    const auto shown = stage.view(base);
    JAGE_CHECK(shown.position.x == 2);
    JAGE_CHECK(shown.fov == 45);
    JAGE_CHECK(shown.focus_distance == 4 && shown.listener_camera);
    auto draw = base;
    renderer::apply_view(draw, shown);
    JAGE_CHECK(draw.camera.layers == 5 && draw.camera.fov == 45 && draw.world.m[12] == 2);
    JAGE_CHECK(renderer::letterbox_height(shown, 160, 120) == 10 && renderer::letterbox_height(shown, 300, 120) == 0);
    stage.advance(20, 20);
    const auto blend = stage.view(base);
    JAGE_CHECK(blend.position.x == 6 && !blend.cut);
    stage.advance(30, 30);
    JAGE_CHECK(stage.view(base).cut && stage.view(base).position.x == 2);
    base.world.m[12] = 18;
    stage.advance(30, 30);
    JAGE_CHECK(stage.view(base).position.x == 10 && stage.view(base).fov == 65);
    base.world.m[12] = 19;
    stage.advance(10, 10);
    renderer::apply_view(base, stage.view(base));
    JAGE_CHECK(base.world.m[12] == 19 && base.camera.fov == 70);
    JAGE_CHECK(stage.stop(h));
}

JAGE_TEST(camera, skip_cuts_or_blends_from_the_playing_shot) {
    ecs::World world;
    const auto actor = world.create<scene::Transform, seq::VirtualCamera>();
    world.get<scene::Transform>(actor)->position.x = 8;
    (void)scene::TransformSystem{}.update(world);
    seq::Settings settings;
    settings.bindings.push_back({"actor", actor});
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":30,
        "bindings":[{"name":"actor","kind":"runtime"}],"tracks":[{"id":1,"type":"camera",
        "clips":[{"start_ns":0,"end_ns":100,"camera":"actor"}]}]})", "skip.sequence.json", doc, error));
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    base.valid = true;
    const auto cut = stage.play(doc, settings);
    JAGE_CHECK(stage.view(base).active && stage.skip(cut));
    const auto released = stage.view(base);
    JAGE_CHECK(!released.active && released.cut);
    JAGE_CHECK(stage.stop(cut));
    doc.root.set("camera", core::json::Object{{"skip_blend_ns", 30}});
    const auto blend = stage.play(doc, settings);
    JAGE_CHECK(stage.view(base).active && stage.skip(blend));
    stage.advance(15, 15);
    base.world.m[12] = 4;
    const auto half = stage.view(base);
    JAGE_CHECK(!half.cut && half.active && half.position.x == 6);
    stage.advance(15, 15);
    const auto end = stage.view(base);
    JAGE_CHECK(!end.active && !end.cut);
    JAGE_CHECK(stage.stop(blend));
}

JAGE_TEST(camera, blend_uses_the_presented_gameplay_pose_and_skip_keeps_the_last_displayed_pose) {
    ecs::World world;
    const auto actor = world.create<scene::Transform, seq::VirtualCamera>();
    const auto game = world.create<scene::Transform>();
    world.get<scene::Transform>(game)->position.x = 4;
    (void)scene::TransformSystem{}.update(world);
    seq::Settings settings;
    settings.bindings = {{"actor", actor}, {"game", game}};
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":30,
        "camera":{"blend_out_ns":20,"skip_blend_ns":30},
        "bindings":[{"name":"actor","kind":"runtime"},{"name":"game","kind":"runtime"}],"tracks":[
        {"id":1,"type":"camera","clips":[{"start_ns":0,"end_ns":100,"camera":"actor"}]},
        {"id":2,"type":"transform","target":"actor","position":[{"t":0,"v":[12,0,0]}]},
        {"id":3,"type":"transform","target":"game","position":[{"t":0,"v":[6,0,0]}]}]})",
        "poses.sequence.json", doc, error));
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    base.valid = true;
    base.entity = game.id();
    base.world = scene::world_of(world, game);
    const auto h = stage.play(doc, settings);
    JAGE_CHECK(stage.seek(h, 90));
    JAGE_CHECK(stage.view(base).position.x == 9);
    JAGE_CHECK(stage.skip(h));
    JAGE_CHECK(stage.view(base).position.x == 9);
    stage.advance(15, 15);
    JAGE_CHECK(stage.view(base).position.x == 6.5);
    stage.advance(15, 15);
    JAGE_CHECK(!stage.view(base).active);
    const auto other = world.create<scene::Transform, seq::VirtualCamera>();
    world.get<seq::VirtualCamera>(other)->priority = 5;
    world.get<seq::VirtualCamera>(other)->fov = 34;
    stage.advance(1, 1);
    const auto free = stage.view(base);
    JAGE_CHECK(free.active && free.fov == 34 && stage.state(h) == seq::State::Invalid && !stage.stop(h));
}

JAGE_TEST(camera, state_selection_uses_a_matching_rig_before_the_fallback) {
    ecs::World world;
    const auto fallback = world.create<scene::Transform, seq::VirtualCamera>();
    const auto combat = world.create<scene::Transform, seq::VirtualCamera, character::CameraState>();
    const auto travel = world.create<scene::Transform, seq::VirtualCamera, character::CameraState>();
    world.get<seq::VirtualCamera>(fallback)->priority = 10;
    world.get<scene::Transform>(combat)->position.x = 4;
    world.get<scene::Transform>(travel)->position.x = 8;
    world.get<character::CameraState>(combat)->name = schema::intern("combat");
    world.get<character::CameraState>(travel)->name = schema::intern("travel");
    (void)scene::TransformSystem{}.update(world);
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    JAGE_CHECK(stage.view(base).position.x == 0);
    stage.set_camera_state(schema::intern("combat"));
    JAGE_CHECK(stage.view(base).position.x == 4);
    stage.set_camera_state(schema::intern("travel"));
    JAGE_CHECK(stage.view(base).position.x == 8);
    stage.set_camera_state({});
    JAGE_CHECK(stage.view(base).position.x == 0);
}

JAGE_TEST(camera, the_first_state_blend_starts_from_the_plain_gameplay_camera) {
    ecs::World world;
    const auto combat = world.create<scene::Transform, seq::VirtualCamera, character::CameraState, character::CameraBlend>();
    world.get<scene::Transform>(combat)->position.x = 10;
    world.get<character::CameraState>(combat)->name = schema::intern("combat");
    world.get<character::CameraBlend>(combat)->duration = 0.1f;
    (void)scene::TransformSystem{}.update(world);
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    base.valid = true;
    base.world.m[12] = 2;
    JAGE_CHECK(!stage.view(base).active);
    stage.set_camera_state(schema::intern("combat"));
    const auto start = stage.view(base);
    JAGE_CHECK(start.active && start.position.x == 2 && !start.cut);
    stage.advance(50'000'000, 50'000'000);
    const auto middle = stage.view(base);
    JAGE_CHECK(middle.active && std::fabs(middle.position.x - 6) < 0.01 && !middle.cut);
    stage.advance(50'000'000, 50'000'000);
    const auto end = stage.view(base);
    JAGE_CHECK(end.active && end.position.x == 10);
}

JAGE_TEST(camera, a_priority_change_cuts_unless_the_new_camera_carries_a_blend) {
    ecs::World world;
    const auto low = world.create<scene::Transform, seq::VirtualCamera>();
    const auto high = world.create<scene::Transform, seq::VirtualCamera, character::CameraBlend>();
    world.get<scene::Transform>(low)->position.x = 2;
    world.get<scene::Transform>(high)->position.x = 10;
    world.get<seq::VirtualCamera>(low)->priority = 1;
    world.get<character::CameraBlend>(high)->duration = 0.1f;
    (void)scene::TransformSystem{}.update(world);
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    const auto first = stage.view(base);
    JAGE_CHECK(first.active && first.position.x == 2);
    world.get<seq::VirtualCamera>(high)->priority = 2;
    const auto start = stage.view(base);
    JAGE_CHECK(start.active && start.position.x == 2 && !start.cut);
    stage.advance(50'000'000, 50'000'000);
    JAGE_CHECK(std::fabs(stage.view(base).position.x - 6) < 0.01);
    stage.advance(50'000'000, 50'000'000);
    JAGE_CHECK(stage.view(base).position.x == 10);
    world.get<seq::VirtualCamera>(low)->priority = 3;
    const auto back = stage.view(base);
    JAGE_CHECK(back.active && back.position.x == 2 && back.cut);
}

JAGE_TEST(camera, a_blend_moves_the_focus_from_the_volumes_and_never_through_zero) {
    constexpr float volume = 10;
    const auto close_to = [](float a, double b) { return std::abs(static_cast<double>(a) - b) < 1e-4 * b; };
    renderer::ExtractedCamera base;
    base.valid = true;
    const auto blend = [&](float from, float to, bool nested) {
        ecs::World world;
        auto& stage = seq::Stage::of(world);
        const auto low = world.create<scene::Transform, seq::VirtualCamera, character::CameraBlend>();
        const auto high = world.create<scene::Transform, seq::VirtualCamera, character::CameraBlend>();
        world.get<seq::VirtualCamera>(low)->focus_distance = from;
        world.get<seq::VirtualCamera>(high)->focus_distance = to;
        world.get<seq::VirtualCamera>(low)->priority = 1;
        world.get<character::CameraBlend>(low)->duration = world.get<character::CameraBlend>(high)->duration = 1;
        (void)scene::TransformSystem{}.update(world);
        std::vector<float> focus;
        const auto look = [&] { focus.push_back(renderer::blended_focus(stage.view(base), volume)); };
        stage.advance(0, 0);
        (void)stage.view(base);
        stage.advance(2000000000, 2000000000);
        look();
        world.get<seq::VirtualCamera>(high)->priority = 2;
        look();
        for (int step = 1; step <= 10; ++step) {
            if (nested && step == 6) {  // the blend turns back half way
                world.get<seq::VirtualCamera>(high)->priority = 0;
                look();
            }
            stage.advance(100000000, 100000000);
            look();
        }
        return focus;
    };
    const auto follows = [&](const std::vector<float>& seen, double from, double to) {
        JAGE_CHECK(seen.size() == 12 && close_to(seen[0], from));
        for (std::size_t i = 1; i < seen.size(); ++i) {
            const double share = static_cast<double>(i - 1) / 10;
            const bool same = close_to(seen[i], 1 / (share / to + (1 - share) / from));
            if (!same) std::printf("    %g of the blend from %g m to %g m: the focus is %g m\n", share, from, to, static_cast<double>(seen[i]));
            JAGE_CHECK(same);
        }
    };
    follows(blend(0, 4, false), 10, 4);
    follows(blend(4, 0, false), 4, 10);
    follows(blend(2, 6, false), 2, 6);
    for (const float seen : blend(0, 0, false)) JAGE_CHECK(seen == volume);
    // turned back half way: from half of the camera's focus to the volume's, one tenth less with each step
    const auto turned = blend(0, 4, true);
    JAGE_CHECK(turned.size() == 13 && close_to(turned[6], 1 / (0.5 / 4 + 0.5 / 10)));
    for (std::size_t i = 7; i < turned.size(); ++i) {
        const double share = 0.5 * (1 - static_cast<double>(i - 7) / 10);
        JAGE_CHECK(close_to(turned[i], 1 / (share / 4 + (1 - share) / 10)));
    }
}

JAGE_TEST(camera, focus_keys_of_zero_leave_their_share_to_the_volume) {
    ecs::World world;
    const auto one = world.create<scene::Transform, seq::VirtualCamera>();
    const auto two = world.create<scene::Transform, seq::VirtualCamera>();
    (void)scene::TransformSystem{}.update(world);
    seq::Settings settings;
    settings.bindings = {{"one", one}, {"two", two}};
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":30,
        "bindings":[{"name":"one","kind":"runtime"},{"name":"two","kind":"runtime"}],
        "tracks":[{"id":1,"type":"camera","clips":[
        {"start_ns":0,"end_ns":80,"camera":"one","focus_distance":[{"t":0,"v":0},{"t":20,"v":4},{"t":40,"v":2}]},
        {"start_ns":60,"end_ns":100,"camera":"two"}]}]})", "focus.sequence.json", doc, error));
    JAGE_CHECK(doc.issues.empty());
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    base.valid = true;
    const auto handle = stage.play(doc, settings);
    const auto at = [&](std::int64_t time, double expected) {
        JAGE_CHECK(stage.seek(handle, time));
        const float seen = renderer::blended_focus(stage.view(base), 10);
        const bool same = std::abs(static_cast<double>(seen) - expected) < 1e-4 * expected;
        if (!same) std::printf("    at %lld ns the focus is %g m, expected %g m\n", static_cast<long long>(time), static_cast<double>(seen), expected);
        JAGE_CHECK(same);
    };
    at(0, 10);
    at(5, 1 / (0.25 / 4 + 0.75 / 10));   // a quarter of the way from the volume's 10 m to 4 m
    at(20, 4);
    at(30, 3);                           // between two distances the curve in metres, as the editor draws it
    at(50, 2);
    at(70, 1 / (0.5 / 2 + 0.5 / 10));    // half of the overlap with a shot that leaves the focus to the volume
    at(90, 10);
    JAGE_CHECK(stage.stop(handle));
}

JAGE_TEST(camera, a_zero_weight_first_frame_keeps_the_selected_camera_for_the_next_frame) {
    ecs::World world;
    const auto combat = world.create<scene::Transform, seq::VirtualCamera, character::CameraState, character::CameraBlend>();
    world.get<scene::Transform>(combat)->position.x = 10;
    world.get<character::CameraState>(combat)->name = schema::intern("combat");
    world.get<character::CameraBlend>(combat)->duration = 0.1f;
    (void)scene::TransformSystem{}.update(world);
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    stage.set_camera_state(schema::intern("combat"));
    JAGE_CHECK(!stage.view(base).active);
    stage.advance(50'000'000, 50'000'000);
    const auto middle = stage.view(base);
    JAGE_CHECK(middle.active && std::fabs(middle.position.x - 5) < 0.01);
    stage.advance(50'000'000, 50'000'000);
    const auto end = stage.view(base);
    JAGE_CHECK(end.active && end.position.x == 10);
}

JAGE_TEST(camera, clear_shot_chooses_the_visible_rig_before_a_higher_priority_hidden_rig) {
    physics::link_physics_components();
    ecs::World world;
    const auto target = world.create<scene::Transform>();
    const auto wall = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(wall)->position = {0, 1, -2};
    world.get<physics::Collider>(wall)->size = {2, 4, 0.4f};
    const auto hidden = world.create<scene::Transform, seq::VirtualCamera, character::CameraRig,
                                     character::CameraDeoccluder, character::CameraState>();
    const auto visible = world.create<scene::Transform, seq::VirtualCamera, character::CameraRig,
                                      character::CameraDeoccluder, character::CameraState>();
    world.get<scene::Transform>(hidden)->position = {0, 2, -4};
    world.get<scene::Transform>(visible)->position = {4, 2, 1};
    world.get<seq::VirtualCamera>(hidden)->priority = 10;
    for (const auto camera : {hidden, visible}) {
        world.get<character::CameraRig>(camera)->target = {target.id()};
        world.get<character::CameraRig>(camera)->composer = character::CameraComposer::Fixed;
        world.get<character::CameraState>(camera)->name = schema::intern("combat");
        world.get<character::CameraState>(camera)->clear_shot = true;
    }
    (void)scene::TransformSystem{}.update(world);
    physics::sync(world);
    auto& stage = seq::Stage::of(world);
    stage.set_camera_state(schema::intern("combat"));
    renderer::ExtractedCamera base;
    const auto selected = stage.view(base);
    JAGE_CHECK(selected.position.x == 4);
    physics::release(world);
}

JAGE_TEST(camera, selection_blend_and_impact_are_stable_at_the_same_presentation_time) {
    ecs::World world;
    const auto fallback = world.create<scene::Transform, seq::VirtualCamera>();
    const auto combat = world.create<scene::Transform, seq::VirtualCamera, character::CameraState,
                                     character::CameraBlend, character::CameraImpulse>();
    world.get<scene::Transform>(combat)->position.x = 10;
    world.get<character::CameraState>(combat)->name = schema::intern("combat");
    world.get<character::CameraBlend>(combat)->duration = 0.1f;
    const auto invalid = world.create<character::CameraImpulse>();
    (void)scene::TransformSystem{}.update(world);
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    JAGE_CHECK(stage.view(base).active);
    const auto hash = ecs::world_hash(world);
    stage.set_camera_state(schema::intern("combat"));
    JAGE_CHECK(stage.view(base).position.x == 0);
    stage.advance(50'000'000, 50'000'000);
    JAGE_CHECK(std::fabs(stage.view(base).position.x - 5) < 0.01);
    stage.advance(50'000'000, 50'000'000);
    JAGE_CHECK(stage.view(base).position.x == 10);
    JAGE_CHECK(stage.emit_camera_impulse(combat, {1, 0, 0}, {0, 0, 0}, 100'000'000, 7));
    JAGE_CHECK(!stage.emit_camera_impulse(invalid, {1, 0, 0}, {0, 0, 0}, 100'000'000, 7));
    stage.advance(10'000'000, 10'000'000);
    const auto shaken = stage.view(base);
    JAGE_CHECK(shaken.position.x != 10);
    JAGE_CHECK(stage.view(base).position.x == shaken.position.x);
    stage.advance(100'000'000, 100'000'000);
    JAGE_CHECK(stage.view(base).position.x == 10);
    JAGE_CHECK(ecs::world_hash(world) == hash);
    (void)fallback;
}

JAGE_TEST(camera, gameplay_damping_uses_elapsed_time_without_changing_the_world) {
    ecs::World world;
    const auto target = world.create<scene::Transform>();
    const auto camera = world.create<scene::Transform, seq::VirtualCamera, character::CameraRig>();
    auto* rig = world.get<character::CameraRig>(camera);
    rig->target = {target.id()};
    rig->damping = 0.1f;
    (void)scene::TransformSystem{}.update(world);
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    JAGE_CHECK(stage.view(base).position.x == 0);
    world.get<scene::Transform>(target)->position.x = 10;
    (void)scene::TransformSystem{}.update(world);
    const auto hash = ecs::world_hash(world);
    stage.advance(100'000'000, 100'000'000);
    const auto half = stage.view(base);
    JAGE_CHECK(std::fabs(half.position.x - 5) < 0.01);
    JAGE_CHECK(stage.view(base).position.x == half.position.x);
    stage.advance(100'000'000, 100'000'000);
    JAGE_CHECK(std::fabs(stage.view(base).position.x - 7.5) < 0.01);
    JAGE_CHECK(ecs::world_hash(world) == hash);
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":1000000000,
        "frame_rate":30,"bindings":[{"name":"rig","kind":"runtime"}],"tracks":[
        {"id":1,"type":"camera","clips":[{"start_ns":0,"end_ns":1000000000,"camera":"rig"}]}]})",
        "rig.sequence.json", doc, error));
    seq::Settings settings;
    settings.bindings = {{"rig", camera}};
    const auto shot = stage.play(doc, settings);
    world.get<scene::Transform>(target)->position.x = 20;
    (void)scene::TransformSystem{}.update(world);
    const auto shot_hash = ecs::world_hash(world);
    JAGE_CHECK(stage.view(base).position.x == 20);
    JAGE_CHECK(ecs::world_hash(world) == shot_hash && stage.stop(shot));
}

JAGE_TEST(camera, split_screen_outputs_select_independent_virtual_cameras) {
    ecs::World world;
    const auto left = world.create<scene::Transform, renderer::Camera>();
    const auto right = world.create<scene::Transform, renderer::Camera>();
    const auto left_rig = world.create<scene::Transform, seq::VirtualCamera, character::CameraRig>();
    const auto right_rig = world.create<scene::Transform, seq::VirtualCamera, character::CameraRig>();
    world.get<scene::Transform>(left_rig)->position.x = 2;
    world.get<scene::Transform>(right_rig)->position.x = 8;
    world.get<character::CameraRig>(left_rig)->output = {left.id()};
    world.get<character::CameraRig>(right_rig)->output = {right.id()};
    (void)scene::TransformSystem{}.update(world);
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera a, b;
    a.entity = left.id();
    b.entity = right.id();
    JAGE_CHECK(stage.view(a, 8.0f / 9.0f, false, true).position.x == 2);
    JAGE_CHECK(stage.view(b, 8.0f / 9.0f, false, true).position.x == 8);
    JAGE_CHECK(stage.view(a).position.x == 2);
}

JAGE_TEST(camera, follow_to_first_person_blend_never_crosses_an_intervening_wall) {
    physics::link_physics_components();
    ecs::World world;
    const auto target = world.create<scene::Transform>();
    const auto wall = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(wall)->position = {0, 1.5f, -0.8f};
    world.get<physics::Collider>(wall)->size = {6, 3, 0.4f};

    const auto follow = world.create<scene::Transform, seq::VirtualCamera, character::CameraRig,
                                     character::CameraDeoccluder, character::CameraState, character::CameraBlend>();
    auto* f_rig = world.get<character::CameraRig>(follow);
    f_rig->target = {target.id()};
    f_rig->composer = character::CameraComposer::Follow;
    f_rig->distance = 4.0f;
    world.get<character::CameraState>(follow)->name = schema::intern("follow");
    world.get<character::CameraBlend>(follow)->duration = 0.2f;

    const auto fp = world.create<scene::Transform, seq::VirtualCamera, character::CameraRig,
                                 character::CameraDeoccluder, character::CameraState, character::CameraBlend>();
    auto* fp_rig = world.get<character::CameraRig>(fp);
    fp_rig->target = {target.id()};
    fp_rig->composer = character::CameraComposer::FirstPerson;
    world.get<character::CameraState>(fp)->name = schema::intern("first_person");
    world.get<character::CameraBlend>(fp)->duration = 0.2f;

    physics::sync(world);
    (void)scene::TransformSystem{}.update(world);
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;

    stage.set_camera_state(schema::intern("follow"));
    (void)stage.view(base);
    stage.advance(250'000'000, 250'000'000);
    const auto start = stage.view(base);
    JAGE_CHECK(start.active && start.position.z > -0.60);

    // Move a wall closer behind the player before blending to first-person and verify every blend frame stays clear.
    world.get<scene::Transform>(wall)->position.z = -0.45f;
    physics::sync(world);
    stage.set_camera_state(schema::intern("first_person"));
    for (int i = 0; i <= 10; ++i) {
        stage.advance(20'000'000, 20'000'000);
        const auto v = stage.view(base);
        JAGE_CHECK(v.active && v.position.z > -0.25);
    }

    // Blend back from first-person to follow and confirm the wall still holds at every intermediate frame.
    stage.set_camera_state(schema::intern("follow"));
    for (int i = 0; i <= 10; ++i) {
        stage.advance(20'000'000, 20'000'000);
        const auto v = stage.view(base);
        JAGE_CHECK(v.active && v.position.z > -0.25);
    }
    physics::release(world);
}

JAGE_TEST(camera, different_target_blend_across_a_wall_interpolates_without_jumping) {
    physics::link_physics_components();
    ecs::World world;
    const auto target_a = world.create<scene::Transform>();
    const auto target_b = world.create<scene::Transform>();
    world.get<scene::Transform>(target_a)->position = {0, 0, 0};
    world.get<scene::Transform>(target_b)->position = {0, 0, -10.0f};
    const auto wall = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(wall)->position = {0, 1.5f, -5.0f};
    world.get<physics::Collider>(wall)->size = {10, 4, 0.5f};

    const auto cam_a = world.create<scene::Transform, seq::VirtualCamera, character::CameraRig,
                                    character::CameraDeoccluder, character::CameraState, character::CameraBlend>();
    auto* rig_a = world.get<character::CameraRig>(cam_a);
    rig_a->target = {target_a.id()};
    rig_a->composer = character::CameraComposer::Follow;
    rig_a->distance = 2.0f;
    world.get<character::CameraState>(cam_a)->name = schema::intern("a");
    world.get<character::CameraBlend>(cam_a)->duration = 0.2f;

    const auto cam_b = world.create<scene::Transform, seq::VirtualCamera, character::CameraRig,
                                    character::CameraDeoccluder, character::CameraState, character::CameraBlend>();
    auto* rig_b = world.get<character::CameraRig>(cam_b);
    rig_b->target = {target_b.id()};
    rig_b->composer = character::CameraComposer::Follow;
    rig_b->distance = 2.0f;
    world.get<character::CameraState>(cam_b)->name = schema::intern("b");
    world.get<character::CameraBlend>(cam_b)->duration = 0.2f;

    physics::sync(world);
    (void)scene::TransformSystem{}.update(world);
    auto& stage = seq::Stage::of(world);
    renderer::ExtractedCamera base;
    stage.set_camera_state(schema::intern("a"));
    (void)stage.view(base);
    stage.advance(250'000'000, 250'000'000);
    const auto va = stage.view(base);
    stage.set_camera_state(schema::intern("b"));
    stage.advance(20'000'000, 20'000'000);
    const auto v1 = stage.view(base);
    // First blend frame stays near camera A rather than snapping across the wall to target B.
    JAGE_CHECK(v1.active && std::abs(v1.position.z - va.position.z) < 2.0);
    physics::release(world);
}

}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
