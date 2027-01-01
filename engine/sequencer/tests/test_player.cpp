#include "../src/bench.hpp"
#include "jage/sequencer/simulation.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/override.hpp"
#include "jage/animation/tools.hpp"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include "jage/sequencer/player.hpp"

#include "jage/assets/assets.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/sequencer/camera.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/replication/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/spline.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/tween/stage.hpp"
#include "jage/weather/cloud_ground.hpp"
#include "jage/weather/weather.hpp"

struct SequenceLamp { float intensity = 7; };
JAGE_COMPONENT(SequenceLamp, 1) { b.internal(); JAGE_FIELD(intensity); }

namespace {
using namespace jage;
using namespace std::string_literals;
namespace seq = jage::sequencer;

seq::Document document(std::string_view tracks, std::string_view bindings = R"([{"name":"ship","kind":"runtime"}])") {
    const std::string bytes = R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":30,"bindings":)" +
        std::string(bindings) + R"(,"tracks":[)" + std::string(tracks) + "]}";
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(bytes, "test.sequence.json", doc, error));
    JAGE_CHECK(doc.issues.empty());
    return doc;
}

struct Fixture {
    ecs::World world;
    sim::Simulation sim{world, 30};
    ecs::Entity ship = world.create<scene::Transform, SequenceLamp>();
    ecs::Entity child = world.create<scene::Transform>();
    seq::Stage& stage = seq::Stage::of(world);
    seq::Settings settings;
    Fixture() {
        world.get<scene::Transform>(child)->position.x = 2;
        JAGE_CHECK(ecs::set_parent(world, child, ship));
        (void)scene::TransformSystem{}.update(world);
        settings.bindings.push_back({"ship", ship});
    }
    float light() const { return world.get_read<SequenceLamp>(ship)->intensity; }
};

JAGE_TEST(player, play_seek_and_visibility_compose_children_outside_the_world) {
    Fixture f;
    const auto doc = document(R"(
        {"id":1,"type":"transform","target":"ship","position":[{"t":0,"v":[0,0,0]},{"t":100,"v":[8,0,0]}]},
        {"id":2,"type":"activation","target":"ship","mode":"visible","clips":[{"start_ns":20,"end_ns":60}]})");
    const auto before = ecs::world_hash(f.world);
    const auto h = f.stage.play(doc, f.settings);
    JAGE_CHECK(h.valid() && f.stage.hidden(f.child));
    f.stage.advance(50, 50);
    JAGE_CHECK(!f.stage.hidden(f.ship) && !f.stage.hidden(f.child));
    const auto middle = f.stage.world_matrix(f.child);
    JAGE_CHECK(middle.m[12] == 6);
    JAGE_CHECK(f.stage.seek(h, 75) && f.stage.hidden(f.child));
    JAGE_CHECK(f.stage.seek(h, 50));
    JAGE_CHECK(f.stage.world_matrix(f.child).m[12] == middle.m[12]);
    JAGE_CHECK(f.stage.pause(h, true));
    f.stage.advance(20, 20);
    JAGE_CHECK(f.stage.time(h) == 50);
    JAGE_CHECK(f.stage.pause(h, false) && f.stage.rate(h, -0.5));
    f.stage.advance(20, 20);
    JAGE_CHECK(f.stage.time(h) == 40);
    JAGE_CHECK(f.stage.stop(h));
    JAGE_CHECK(!f.stage.hidden(f.child) && f.stage.world_matrix(f.child).m[12] == 2);
    JAGE_CHECK(ecs::world_hash(f.world) == before);
}

JAGE_TEST(player, skip_sets_the_end_value_and_notifies_in_time_order_once) {
    Fixture f;
    const auto doc = document(R"(
        {"id":1,"type":"property","target":"ship","path":"SequenceLamp.intensity","keys":[{"t":0,"v":0},{"t":100,"v":50}]},
        {"id":2,"type":"action","clips":[{"start_ns":60,"action":"signal","args":{"name":"B"},"on_skip":"always"}]},
        {"id":3,"type":"action","clips":[{"start_ns":40,"action":"signal","args":{"name":"A"},"on_skip":"always"},
            {"start_ns":50,"action":"signal","args":{"name":"ignored"}}]})");
    std::string log;
    f.settings.signal = [&](seq::Handle, std::string_view name, std::string_view) { log += name; };
    f.settings.finished = [&](seq::Handle, seq::Result result) { if (result == seq::Result::Skipped) log += '!'; };
    const auto h = f.stage.play(doc, f.settings);
    JAGE_CHECK(f.stage.skip(h));
    JAGE_CHECK(!f.stage.skip(h));
    JAGE_CHECK(log == "AB!" && f.light() == 50);
}

JAGE_TEST(player, counted_frame_writes_restore_and_refuse_a_ghost_ancestor) {
    Fixture f;
    const auto doc = document(R"(
        {"id":1,"type":"property","target":"ship","path":"SequenceLamp.intensity","after":"restore","keys":[{"t":0,"v":5}]},
        {"id":2,"type":"activation","target":"ship","mode":"enabled","after":"restore","clips":[{"start_ns":50,"end_ns":90}]})");
    const auto h = f.stage.play(doc, f.settings);
    JAGE_CHECK(f.light() == 5 && !f.world.enabled(f.ship));
    JAGE_CHECK(tween::Stage::of(f.world).frame_writes() >= 2);
    JAGE_CHECK(f.stage.stop(h) && f.light() == 7 && f.world.enabled(f.ship));
    const auto ghost = f.world.create<replication::NetGhost>();
    JAGE_CHECK(ecs::set_parent(f.world, f.ship, ghost));
    const auto before = core::diagnostic_counts().error;
    const auto refused = f.stage.play(doc, f.settings);
    f.stage.advance(10, 10);
    JAGE_CHECK(f.light() == 7 && f.world.enabled(f.ship));
    JAGE_CHECK(core::diagnostic_counts().error == before + 2);
    JAGE_CHECK(f.stage.stop(refused));
}

JAGE_TEST(player, a_loop_restarts_at_zero_and_a_held_track_lasts_until_stop) {
    Fixture f;
    const auto doc = document(R"(
        {"id":1,"type":"transform","target":"ship","after":"hold","position":[{"t":0,"v":[0,0,0]},{"t":100,"v":[8,0,0]}]})");
    f.settings.wrap = seq::Wrap::Loop;
    const auto loop = f.stage.play(doc, f.settings);
    f.stage.advance(125, 125);
    JAGE_CHECK(f.stage.time(loop) == 25 && f.stage.world_matrix(f.ship).m[12] == 2);
    JAGE_CHECK(f.stage.stop(loop));
    f.settings.wrap = seq::Wrap::Once;
    const auto once = f.stage.play(doc, f.settings);
    f.stage.advance(125, 125);
    JAGE_CHECK(f.stage.world_matrix(f.ship).m[12] == 8);
    JAGE_CHECK(f.stage.stop(once) && f.stage.world_matrix(f.ship).m[12] == 0);
}

JAGE_TEST(player, recorder_and_connection_targets_are_rechecked_before_writes) {
    Fixture f;
    const auto doc = document(R"({"id":8,"type":"property","target":"ship","path":"SequenceLamp.intensity",
        "keys":[{"t":0,"v":0},{"t":100,"v":100}]})");
    const auto h = f.stage.play(doc, f.settings);
    f.sim.set_recording(true);
    JAGE_CHECK(!seq::frame_write_allowed(f.world, f.ship));
    f.stage.advance(10, 10);
    JAGE_CHECK(f.light() == 0);
    f.sim.set_recording(false);
    const auto connection = f.world.create<replication::NetCommandTarget>();
    f.world.get<replication::NetCommandTarget>(connection)->target.id = f.ship.id();
    JAGE_CHECK(!seq::frame_write_allowed(f.world, f.ship));
    f.stage.advance(10, 10);
    JAGE_CHECK(f.light() == 0);
    f.world.destroy(connection);
    JAGE_CHECK(seq::frame_write_allowed(f.world, f.ship));
    f.stage.advance(10, 10);
    JAGE_CHECK(f.stage.time(h) == 30 && f.light() == 100.0f * 0.3f);
    JAGE_CHECK(f.stage.stop(h));
}

// Acceptance (manual 38, "Clouds and the land"): a timeline keys the heights of the clouds, and what falls from them reads the keyed ones.
JAGE_TEST(player, the_heights_of_the_clouds_and_the_second_layer_are_keyed_over_the_shot) {
    Fixture f;
    f.world.add(f.ship, ecs::type_id<weather::Weather>());
    weather::Weather& sky = *f.world.get<weather::Weather>(f.ship);
    sky.preset = sky.target = weather::WeatherPreset::Custom;
    sky.cloud_coverage = 0.6f;
    const auto doc = document(R"(
        {"id":1,"type":"property","target":"ship","path":"Weather.cloud_altitude","keys":[{"t":0,"v":2800},{"t":100,"v":800}]},
        {"id":2,"type":"property","target":"ship","path":"Weather.cloud_spread","keys":[{"t":0,"v":0},{"t":100,"v":400}]},
        {"id":3,"type":"property","target":"ship","path":"Weather.second_coverage","keys":[{"t":0,"v":0},{"t":100,"v":0.5}]})");
    const auto h = f.stage.play(doc, f.settings);
    const float high = weather::cloud_over(weather::cloud_moment(f.world, 0, 30).sky(), 0, 0).base;
    f.stage.advance(50, 50);
    const weather::ResolvedWeather middle = weather::resolve(f.world, 0, 30);
    JAGE_CHECK(middle.cloud_altitude == 1800 && middle.cloud_spread == 200 && middle.second_coverage == 0.25f);
    f.stage.advance(50, 50);
    const float low = weather::cloud_over(weather::cloud_moment(f.world, 0, 30).sky(), 0, 0).base;
    std::printf("    the base over the world's middle keyed from %.0f to %.0f m\n", static_cast<double>(high), static_cast<double>(low));
    JAGE_CHECK(high - low > 1500);
    JAGE_CHECK(f.stage.stop(h));
}

JAGE_TEST(player, a_client_refuses_game_state_at_bind_and_allows_only_local_light_writes) {
    Fixture f;
    (void)f.world.create<replication::NetTime>();
    const auto doc = document(R"({"id":8,"type":"property","target":"ship","path":"SequenceLamp.intensity",
        "keys":[{"t":0,"v":0},{"t":100,"v":100}]})");
    const auto errors = core::diagnostic_counts().error;
    const auto game = f.stage.play(doc, f.settings);
    JAGE_CHECK(f.light() == 7 && core::diagnostic_counts().error == errors + 1);
    JAGE_CHECK(f.stage.stop(game));
    f.world.add(f.ship, ecs::type_id<renderer::Light>());
    const auto light = document(R"({"id":9,"type":"property","target":"ship","path":"Light.intensity",
        "keys":[{"t":0,"v":12},{"t":100,"v":20}]})");
    const auto type = ecs::type_id<renderer::Light>();
    JAGE_CHECK(schema::find_type(type)->client);
    JAGE_CHECK(!schema::find_type(type)->engine_owned);
    JAGE_CHECK(!f.sim.accesses(sim::Group::Predicted, f.ship, type));
    JAGE_CHECK(seq::frame_write_allowed(f.world, f.ship));
    const auto local = f.stage.play(light, f.settings);
    JAGE_CHECK(f.world.get_read<renderer::Light>(f.ship)->intensity == 12);
    f.world.add(f.ship, ecs::type_id<animation::BoneSpaceAdjuster>());
    const auto pose = f.stage.play(document(R"({"id":10,"type":"property","target":"ship","path":"BoneSpaceAdjuster.weight",
        "keys":[{"t":0,"v":0.25},{"t":100,"v":1}]})"), f.settings);
    JAGE_CHECK(f.world.get_read<animation::BoneSpaceAdjuster>(f.ship)->weight == 0.25f && f.stage.stop(pose));
    const auto connection = f.world.create<replication::NetCommandTarget>();
    f.world.get<replication::NetCommandTarget>(connection)->target.id = f.ship.id();
    f.stage.advance(50, 50);
    JAGE_CHECK(f.world.get_read<renderer::Light>(f.ship)->intensity == 12);
    f.world.destroy(connection);
    sim::System predicted;
    predicted.group = sim::Group::Predicted;
    predicted.name = "test.light";
    predicted.reads = {ecs::type_id<renderer::Light>()};
    predicted.main = [](ecs::World&, const sim::Tick&, void*) {};
    JAGE_CHECK(f.sim.add(std::move(predicted)) != sim::kNoSystem);
    f.stage.advance(10, 10);
    JAGE_CHECK(f.world.get_read<renderer::Light>(f.ship)->intensity == 12);
    JAGE_CHECK(f.stage.stop(local));
}

JAGE_TEST(player, a_manifest_prefab_names_a_registered_project_prefab) {
    test::TempDir temp{"jage-prefab", false};
    const auto& root = temp.path();
    scene::Project project;
    std::string error;
    JAGE_CHECK(scene::Project::create(root, "ships", error) && project.open(root, error));
    scene::Document prefab;
    prefab.set_name("landing");
    prefab.set_kind(scene::DocumentKind::Prefab);
    prefab.create("ship", {}).components["Transform"] = core::json::Object{};
    std::vector<scene::Issue> issues;
    JAGE_CHECK(project.add_document("landing", "prefab") && project.save_document("landing", prefab, issues, error) && project.save(error));
    const auto file = platform::join(root, "assets/landing.prefab");
    JAGE_CHECK(platform::write_text(file, R"({"prefab":"landing"})"));
    assets::Database database(root);
    JAGE_CHECK(database.open());
    database.scan();
    const auto asset = database.find_path("landing.prefab");
    JAGE_CHECK(asset != nullptr);
    if (!asset) return;
    scripting::bindings::bind_project(root);
    scripting::bindings::bind_assets(&database);
    struct Unbind { ~Unbind() { scripting::bindings::bind_assets(nullptr); scripting::bindings::bind_project({}); } } unbind;
    const auto doc = document(std::string(R"({"id":1,"type":"activation","mode":"spawn","target":"ship",
        "clips":[{"start_ns":10,"end_ns":80,"prefab":")") + asset->id.str() + R"("}]})");
    Fixture f;
    const auto resolve = [&](std::uint64_t id) { return id == asset->id.value ? database.checked_file(asset->path) : std::string{}; };
    seq::Document checked;
    const core::ProfilerConsumer recording;
    core::reset();
    JAGE_CHECK(seq::load_document(seq::write_document(doc), "landing.sequence.json", checked, error, resolve) && checked.issues.empty());
    const auto h = f.stage.play(doc, f.settings);
    f.stage.advance(20, 20);
    JAGE_CHECK(ecs::children_of(f.world, f.ship).size() == 2);
    JAGE_CHECK(f.stage.stop(h) && ecs::children_of(f.world, f.ship).size() == 1);
    unsigned opens = 0;
    const auto capture = core::capture();
    for (const auto& zone : capture.zones) if (zone.name == "scene.project.open") ++opens;
    if (opens != 1) {
        std::printf("    the project was opened %u times, %zu zones:\n", opens, capture.zones.size());
        for (const auto& zone : capture.zones) std::printf("      thread %llu from %lld to %lld ns %s\n", static_cast<unsigned long long>(zone.thread), static_cast<long long>(zone.start), static_cast<long long>(zone.end), std::string(zone.name).c_str());
    }
    JAGE_CHECK(opens == 1);
    JAGE_CHECK(platform::write_text(file, R"({"prefab":"absent"})"));
    const auto errors = core::diagnostic_counts().error;
    JAGE_CHECK(seq::load_document(seq::write_document(doc), "landing.sequence.json", checked, error, resolve));
    JAGE_CHECK(!checked.issues.empty() && checked.issues.front().find("landing.prefab") != std::string::npos);
    const auto missing = f.stage.play(doc, f.settings);
    f.stage.advance(20, 20);
    JAGE_CHECK(ecs::children_of(f.world, f.ship).size() == 1 && core::diagnostic_counts().error > errors);
    JAGE_CHECK(f.stage.stop(missing));
}

JAGE_TEST(player, director_maps_scene_references_and_nested_cues_share_the_parent_clock) {
    Fixture f;
    const auto director = f.world.create<seq::SequenceDirector>();
    auto* entry = f.world.get<seq::SequenceDirector>(director);
    entry->bindings.push_back({schema::intern("ship"), schema::EntityRef{f.ship.id()}});
    entry->sequence.id = 1;
    entry->rate = 2;
    const auto parent = document(R"(
        {"id":1,"type":"sequence","clips":[{"start_ns":20,"end_ns":90,"sequence":"0000000000000002","bindings":{"prop":"ship"}}]},
        {"id":2,"type":"action","clips":[{"start_ns":40,"action":"signal","args":{"name":"parent"}}]})",
        R"([{"name":"ship","kind":"scene"}])");
    const auto child = document(R"(
        {"id":1,"type":"transform","target":"prop","position":[{"t":0,"v":[0,0,0]},{"t":100,"v":[10,0,0]}]},
        {"id":2,"type":"action","clips":[{"start_ns":10,"action":"signal","args":{"name":"nested"}}]})",
        R"([{"name":"prop","kind":"runtime"}])");
    seq::Settings settings;
    settings.load = [&](seq::SequenceRef ref, seq::Document& out, std::string&) {
        out = ref.id == 1 ? parent : child;
        return true;
    };
    std::string log;
    settings.signal = [&](seq::Handle, std::string_view name, std::string_view) { log += name; };
    const auto h = f.stage.play(director, settings);
    JAGE_CHECK(h.valid() && f.stage.duration(h) == 100);
    f.sim.present(35);
    JAGE_CHECK(f.stage.time(h) == 70 && f.stage.world_matrix(f.ship).m[12] == 5);
    JAGE_CHECK(log == "nestedparent");
    JAGE_CHECK(f.stage.seek(h, 10) && f.stage.world_matrix(f.ship).m[12] == 0);
    JAGE_CHECK(f.stage.seek(h, 70) && log == "nestedparent");
    JAGE_CHECK(f.stage.stop(h));
}

JAGE_TEST(player, spline_and_presentation_composition_allocate_nothing_once_warm) {
    Fixture f;
    const auto path = f.world.create<spline::Spline, scene::Transform>();
    auto* spline = f.world.get<spline::Spline>(path);
    spline->points = {{0, 0, 0}, {8, 0, 0}, {12, 0, -4}};
    const auto curve = spline::Curve::from(*spline);
    const auto frames = spline::build_frame_table(curve);
    f.settings.bindings.push_back({"rail", path});
    const auto doc = document(R"(
        {"id":1,"type":"transform","target":"ship","path":"rail","orient":"frame","distance":[{"t":0,"v":0},{"t":100,"v":8}]})",
        R"([{"name":"ship","kind":"runtime"},{"name":"rail","kind":"scene"}])");
    const auto h = f.stage.play(doc, f.settings);
    f.stage.advance(50, 50);
    const auto middle = f.stage.world_matrix(f.ship);
    const auto frame = spline::frame_at(curve, frames, 4);
    JAGE_CHECK(middle.m[12] == static_cast<float>(frame.position.x) && middle.m[14] == static_cast<float>(frame.position.z));
    test_alloc::start();
    for (int i = 0; i < 10; ++i) {
        f.stage.advance(1, 1);
        (void)f.stage.world_matrix(f.child);
    }
    const auto count = test_alloc::stop();
    if (test_alloc::counts()) JAGE_CHECK(count.thread_count == 0);
    JAGE_CHECK(f.stage.stop(h));
}

JAGE_TEST(player, five_posed_actors_allocate_nothing_once_warm) {
    namespace an = jage::animation;
    constexpr int kActors = 5, kJoints = 48;
    Fixture f;
    an::ClipSource source;
    source.name = "sway";
    source.duration = 1;
    source.root_bone = "joint0";
    for (int j = 0; j < kJoints; ++j) {
        auto& bone = source.bones.emplace_back();
        bone.bone = "joint" + std::to_string(j);
        bone.has_t = true;
        bone.t[0].keys = {{0, 0, 1, 1}, {1, 1, 1, 1}};
        bone.t[1].keys = {{0, 0}};
        bone.t[2].keys = {{0, 0}};
    }
    an::register_clip(43, an::compress(source));
    std::string names, tracks;
    ecs::Entity last;
    for (int a = 0; a < kActors; ++a) {
        const std::string name = "actor" + std::to_string(a);
        const auto actor = f.world.create<scene::Transform>();
        for (int j = 0; j < kJoints; ++j) {
            last = f.world.create<scene::Transform, scene::EntityName>();
            f.world.get<scene::EntityName>(last)->name = schema::intern("joint" + std::to_string(j));
            JAGE_CHECK(ecs::set_parent(f.world, last, actor));
        }
        f.settings.bindings.push_back({name, actor});
        names += (a == 0 ? "" : ",") + R"({"name":")"s + name + R"(","kind":"runtime"})";
        tracks += (a == 0 ? "" : ",") + R"({"id":)"s + std::to_string(a + 1) + R"(,"type":"animation","target":")" + name +
                  R"(","clips":[{"start_ns":0,"end_ns":1000000000,"clip":"000000000000002b"}]})";
    }
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":30,"bindings":[)" + names +
                                      R"(],"tracks":[)" + tracks + "]}", "sway.sequence.json", doc, error) && doc.issues.empty());
    const auto h = f.stage.play(doc, f.settings);
    JAGE_CHECK(h.valid());
    const auto frames = [&](int n) {
        for (int i = 0; i < n; ++i) {
            f.stage.advance(5'000'000, 5'000'000);
            (void)f.stage.world_matrix(last);
        }
    };
    frames(16);
    const float before = f.stage.world_matrix(last).m[12];
    test_alloc::start();
    frames(64);
    const auto count = test_alloc::stop();
    JAGE_CHECK(std::abs(f.stage.world_matrix(last).m[12] - before - 0.32f) < 0.001f);
    JAGE_CHECK(an::presented(f.world).worlds->size() == static_cast<std::size_t>(kActors * kJoints));
    if (test_alloc::counts()) {
        std::printf("    64 warm frames of %d actors: %llu allocations\n", kActors, static_cast<unsigned long long>(count.thread_count));
        JAGE_CHECK(count.thread_count == 0);
    } else std::printf("    %s\n", test_alloc::not_counted());
    JAGE_CHECK(f.stage.stop(h));
    an::present_world(f.world, 0, 0);
    JAGE_CHECK(an::presented(f.world).worlds->empty());
}

JAGE_TEST(player, spawn_clips_cross_once_and_leave_no_children_after_stop) {
    Fixture f;
    const auto prefab = f.world.create<scene::Transform>();
    f.settings.prefab = [&](ecs::World&, std::uint64_t id) { return id == 2 ? prefab : ecs::Entity{}; };
    const auto doc = document(R"({"id":1,"type":"activation","mode":"spawn","target":"ship",
        "clips":[{"start_ns":10,"end_ns":80,"prefab":"0000000000000002"}]})");
    const auto h = f.stage.play(doc, f.settings);
    JAGE_CHECK(h.valid() && ecs::children_of(f.world, f.ship).size() == 1);
    JAGE_CHECK(f.stage.seek(h, 20) && ecs::children_of(f.world, f.ship).size() == 1);
    JAGE_CHECK(f.stage.seek(h, 0));
    f.stage.advance(20, 20);
    f.stage.advance(20, 20);
    JAGE_CHECK(ecs::children_of(f.world, f.ship).size() == 2);
    JAGE_CHECK(f.stage.stop(h) && ecs::children_of(f.world, f.ship).size() == 1);
    JAGE_CHECK(f.world.alive(prefab));
}

JAGE_TEST(player, play_on_start_uses_a_project_asset_once_and_releases_on_removal) {
    test::TempDir temp{"jage-director", false};
    const auto& root = temp.path();
    std::string error;
    JAGE_CHECK(scene::Project::create(root, "director", error));
    const auto doc = document(R"({"id":1,"type":"transform","target":"ship",
        "position":[{"t":0,"v":[1,0,0]},{"t":100,"v":[9,0,0]}]})", R"([{"name":"ship","kind":"scene"}])");
    JAGE_CHECK(platform::write_text(platform::join(root, "assets/start.sequence.json"), seq::write_document(doc)));
    assets::Database database(root);
    JAGE_CHECK(database.open());
    database.scan();
    const auto asset = database.find_path("start.sequence.json");
    JAGE_CHECK(asset != nullptr);
    if (!asset) return;
    scripting::bindings::bind_assets(&database);
    struct Unbind { ~Unbind() { scripting::bindings::bind_assets(nullptr); } } unbind;
    Fixture f;
    const auto entity = f.world.create<seq::SequenceDirector>();
    auto* director = f.world.get<seq::SequenceDirector>(entity);
    director->sequence.id = asset->id.value;
    director->bindings.push_back({schema::intern("ship"), schema::EntityRef{f.ship.id()}});
    director->play_on_start = true;
    f.sim.present(10);
    const auto running = f.stage.playing_director(entity);
    JAGE_CHECK(running.valid() && f.stage.time(running) == 0);
    JAGE_CHECK(f.stage.world_matrix(f.ship).m[12] == 1);
    f.sim.present(50);
    JAGE_CHECK(f.stage.world_matrix(f.ship).m[12] == 5);
    JAGE_CHECK(f.stage.playing_director(entity) == running && f.stage.time(running) == 50);
    f.world.destroy(entity);
    f.sim.present(10);
    JAGE_CHECK(!f.stage.playing_director(entity).valid());
    JAGE_CHECK(f.stage.world_matrix(f.ship).m[12] == 0);
}

JAGE_TEST(player, unscaled_time_and_missing_bindings_are_local_to_each_world) {
    Fixture first, other;
    auto doc = document(R"({"id":1,"type":"transform","target":"ship",
        "position":[{"t":0,"v":[0,0,0]},{"t":100,"v":[8,0,0]}]})");
    doc.root.set("time", "unscaled");
    const auto a = first.stage.play(doc, first.settings);
    const auto before = core::diagnostic_counts().warning;
    const auto b = other.stage.play(doc);
    JAGE_CHECK(core::diagnostic_counts().warning == before + 1);
    JAGE_CHECK(!other.stage.stop(a) && !first.stage.skip(b));
    first.stage.advance(0, 50);
    other.stage.advance(0, 50);
    JAGE_CHECK(first.stage.world_matrix(first.ship).m[12] == 4 && other.stage.world_matrix(other.ship).m[12] == 0);
    JAGE_CHECK(first.stage.stop(a) && other.stage.stop(b));
}

JAGE_TEST(player, spawn_bindings_own_local_instances_and_never_copy_ghosts) {
    Fixture f;
    const auto prefab = f.world.create<SequenceLamp, scene::Transform>();
    f.settings.prefab = [&](ecs::World&, std::uint64_t) { return prefab; };
    const auto doc = document(R"({"id":1,"type":"activation","target":"local","mode":"visible",
        "clips":[{"start_ns":10,"end_ns":60}]})", R"([{"name":"local","kind":"spawn","prefab":"0000000000000002"}])");
    const auto h = f.stage.play(doc, f.settings);
    ecs::QueryDesc desc;
    desc.all.push_back(ecs::type_id<SequenceLamp>());
    ecs::Query lamps(f.world, std::move(desc));
    JAGE_CHECK(lamps.entity_count() == 3);
    ecs::Entity copy{};
    lamps.each_chunk([&](ecs::ChunkView& chunk) {
        for (auto entity : chunk.entities()) if (entity != prefab && entity != f.ship) copy = entity;
    });
    JAGE_CHECK(copy.valid() && f.stage.hidden(copy));
    f.stage.advance(20, 20);
    JAGE_CHECK(!f.stage.hidden(copy));
    JAGE_CHECK(f.stage.stop(h) && !f.world.alive(copy) && f.world.alive(prefab));
    f.world.add(prefab, ecs::type_id<replication::NetGhost>());
    const auto before = core::diagnostic_counts().warning;
    const auto rejected = f.stage.play(doc, f.settings);
    JAGE_CHECK(lamps.entity_count() == 2 && core::diagnostic_counts().warning == before + 1);
    JAGE_CHECK(f.stage.stop(rejected));
}

JAGE_TEST(player, stopped_handles_are_invalid_and_finish_callbacks_can_stop_their_play) {
    Fixture f;
    auto doc = document(R"({"id":1,"type":"property","target":"ship","after":"restore",
        "path":"SequenceLamp.intensity","keys":[{"t":0,"v":15}]})");
    int calls = 0;
    f.settings.finished = [&](seq::Handle handle, seq::Result result) {
        ++calls;
        JAGE_CHECK(result == seq::Result::Finished && f.light() == 7);
        JAGE_CHECK(f.stage.stop(handle));
    };
    const auto h = f.stage.play(doc, f.settings);
    JAGE_CHECK(h.valid() && f.light() == 15);
    f.stage.advance(120, 120);
    JAGE_CHECK(calls == 1 && f.stage.state(h) == seq::State::Invalid && !f.stage.seek(h, 0));
    doc.root.set("duration_ns", 0);
    const auto instant = f.stage.play(doc, f.settings);
    JAGE_CHECK(calls == 2 && f.stage.state(instant) == seq::State::Invalid);
}

JAGE_TEST(player, mirror_swaps_left_and_right_by_the_avatar_and_refuses_a_rig_without_one) {
    namespace an = jage::animation;
    Fixture f;
    const auto bone = [&](ecs::Entity parent, std::string_view name, float x) {
        const auto e = f.world.create<scene::Transform, scene::EntityName>();
        f.world.get<scene::Transform>(e)->position.x = x;
        f.world.get<scene::EntityName>(e)->name = schema::intern(name);
        JAGE_CHECK(ecs::set_parent(f.world, e, parent));
        return e;
    };
    const auto hips = bone(f.ship, "Hips", 0);
    const auto left = bone(hips, "LeftUpperLeg", 1), right = bone(hips, "RightUpperLeg", -1);
    (void)scene::TransformSystem{}.update(f.world);
    an::ClipSource source;
    source.name = "lift";
    source.duration = 1;
    const struct { const char* name; float x, y; } legs[] = {{"LeftUpperLeg", 1, 0.5f}, {"RightUpperLeg", -1, 0}};
    for (const auto& leg : legs) {
        auto& curves = source.bones.emplace_back();
        curves.bone = leg.name;
        curves.has_t = true;
        curves.t[0].keys = {{0, leg.x}};
        curves.t[1].keys = {{0, leg.y}};
        curves.t[2].keys = {{0, 0}};
    }
    an::register_clip(42, an::compress(source));
    an::Avatar avatar;
    avatar.name = "legs";
    avatar.profile = "humanoid";
    avatar.skeleton.names = {"Hips", "LeftUpperLeg", "RightUpperLeg"};
    avatar.skeleton.parents = {-1, 0, 0};
    avatar.skeleton.rest = {an::Bone{}, an::Bone{{1, 0, 0}}, an::Bone{{-1, 0, 0}}};
    avatar.map = {{"Hips", "Hips"}, {"LeftUpperLeg", "LeftUpperLeg"}, {"RightUpperLeg", "RightUpperLeg"}};
    an::register_avatar(51, avatar);
    f.world.add(f.ship, ecs::type_id<an::Animator>());
    f.world.get<an::Animator>(f.ship)->avatar.id = 51;
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":30,
        "bindings":[{"name":"ship","kind":"runtime"}],"tracks":[{"id":1,"type":"animation","target":"ship","clips":[
        {"start_ns":0,"end_ns":1000000000,"clip":"000000000000002a","mirror":true}]}]})", "lift.sequence.json", doc, error));
    const auto h = f.stage.play(doc, f.settings);
    JAGE_CHECK(h.valid() && f.stage.seek(h, 500000000));
    const auto l = f.stage.world_matrix(left), r = f.stage.world_matrix(right);
    JAGE_CHECK(std::abs(r.m[13] - 0.5f) < 0.001f && std::abs(r.m[12] + 1) < 0.001f);
    JAGE_CHECK(std::abs(l.m[13]) < 0.001f && std::abs(l.m[12] - 1) < 0.001f);
    JAGE_CHECK(f.stage.stop(h));
    std::string warnings;
    core::set_diagnostic_sink([](const core::Diagnostic& d, void* user) {
        if (d.severity == core::Severity::Warning) *static_cast<std::string*>(user) += std::string(d.message) + "\n";
    }, &warnings);
    f.world.get<an::Animator>(f.ship)->avatar.id = 0;
    const auto plain = f.stage.play(doc, f.settings);
    JAGE_CHECK(plain.valid() && f.stage.seek(plain, 500000000));
    const auto unmirrored = f.stage.world_matrix(left);
    test::install_sink();
    JAGE_CHECK(warnings.find("plays unmirrored") != std::string::npos);
    JAGE_CHECK(std::abs(unmirrored.m[13] - 0.5f) < 0.001f && std::abs(unmirrored.m[12] - 1) < 0.001f);
    JAGE_CHECK(f.stage.stop(plain));
}

JAGE_TEST(player, clip_times_crossfade_and_present_root_motion_without_a_tick) {
    namespace an = jage::animation;
    Fixture f;
    f.world.add(f.child, ecs::type_id<scene::EntityName>());
    f.world.get<scene::EntityName>(f.child)->name = schema::intern("hip");
    const auto take = [](float offset, float travel) {
        an::ClipSource source;
        source.name = "step";
        source.duration = 1;
        source.root_bone = "hip";
        auto& hip = source.bones.emplace_back();
        hip.bone = "hip";
        hip.has_t = true;
        hip.t[0].keys = {{0, offset, travel, travel}, {1, offset + travel, travel, travel}};
        hip.t[1].keys = {{0, 0}};
        hip.t[2].keys = {{0, 0}};
        return an::compress(source);
    };
    an::register_clip(31, take(2, 4));
    an::register_clip(32, take(-8, 0));
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":1500000000,"frame_rate":30,
        "bindings":[{"name":"ship","kind":"runtime"}],"tracks":[{"id":1,"type":"animation","target":"ship","clips":[
        {"start_ns":0,"end_ns":1000000000,"clip":"000000000000001f","root_motion":"presented"},
        {"start_ns":500000000,"end_ns":1500000000,"clip":"0000000000000020"}]}]})",
        "step.sequence.json", doc, error));
    JAGE_CHECK(doc.issues.empty());
    const auto before = ecs::world_hash(f.world);
    const auto h = f.stage.play(doc, f.settings);
    JAGE_CHECK(h.valid() && f.stage.seek(h, 250000000));
    JAGE_CHECK(std::abs(f.stage.world_matrix(f.ship).m[12] - 1) < 0.001f);
    JAGE_CHECK(std::abs(f.stage.world_matrix(f.child).m[12] - 3) < 0.001f);
    JAGE_CHECK(f.stage.seek(h, 750000000));
    JAGE_CHECK(std::abs(f.stage.world_matrix(f.child).m[12] + 1.5f) < 0.001f);
    JAGE_CHECK(f.stage.seek(h, 1250000000));
    JAGE_CHECK(std::abs(f.stage.world_matrix(f.child).m[12] + 8) < 0.001f);
    JAGE_CHECK(f.stage.seek(h, 500000000));
    f.sim.present(250000000);
    JAGE_CHECK(std::abs(f.stage.world_matrix(f.child).m[12] + 1.5f) < 0.001f);
    JAGE_CHECK(f.stage.stop(h) && f.stage.world_matrix(f.child).m[12] == 2);
    JAGE_CHECK(ecs::world_hash(f.world) == before);
}

// Bug: the world moved the figure by the take and the pose kept the same way, so the body was drawn twice as far.
JAGE_TEST(player, a_take_that_moves_its_figure_in_the_world_draws_the_body_there_once) {
    namespace an = jage::animation;
    for (const bool kept : {false, true}) {
        Fixture f;
        f.world.add(f.child, ecs::type_id<scene::EntityName>());
        f.world.get<scene::EntityName>(f.child)->name = schema::intern("hip");
        an::ClipSource source;
        source.name = "step";
        source.duration = 1;
        source.root_bone = "hip";
        source.settings.bake_xz = kept;
        auto& hip = source.bones.emplace_back();
        hip.bone = "hip";
        hip.has_t = true;
        hip.t[0].keys = {{0, 0, 4, 4}, {1, 4, 4, 4}};
        hip.t[1].keys = {{0, 0}};
        hip.t[2].keys = {{0, 0}};
        an::register_clip(47, an::compress(source));
        seq::Document doc;
        std::string error;
        JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"clock":"simulation","duration_ns":1000000000,"frame_rate":30,
            "bindings":[{"name":"ship","kind":"runtime"}],"tracks":[{"id":1,"type":"animation","target":"ship","clips":[
            {"start_ns":0,"end_ns":1000000000,"clip":"000000000000002f","root_motion":"world"}]}]})", "world.sequence.json", doc, error));
        JAGE_CHECK(doc.issues.empty());
        seq::register_sequence(f.world, seq::SequenceRef{453}, doc);
        auto& d = *f.world.get<seq::SequenceDirector>(f.world.create<seq::SequenceDirector>());
        d.clock = seq::Clock::Simulation;
        d.sequence.id = 453;
        d.play_on_start = true;
        d.bindings.push_back({schema::intern("ship"), schema::EntityRef{f.ship.id()}});
        f.sim.run(15);
        f.sim.present(0, 0);
        const float figure = f.world.get_read<scene::Transform>(f.ship)->position.x, body = f.stage.world_matrix(f.child).m[12];
        std::printf("    way in the %s: after half of a take of 4 m the figure stands %.3f m ahead, the body is drawn %.3f m ahead\n", kept ? "pose" : "figure", static_cast<double>(figure), static_cast<double>(body));
        JAGE_CHECK(std::abs(figure - (kept ? 0.0f : 2.0f)) < 0.01f && std::abs(body - 2) < 0.01f);
    }
}

JAGE_TEST(readiness, preparing_an_animation_loads_its_clip_without_posing_the_character) {
    test::TempDir dir{"jage-prepare-clip", false};
    std::string error;
    JAGE_CHECK(scene::Project::create(dir.path(), "ready", error));
    animation::ClipSource source;
    source.name = "step";
    source.duration = 1;
    auto& hip = source.bones.emplace_back();
    hip.bone = "hip";
    hip.has_t = true;
    hip.t[0].keys = {{0, 7}};
    hip.t[1].keys = {{0, 0}};
    hip.t[2].keys = {{0, 0}};
    const auto path = platform::join(dir.path(), "assets/step.clip.json");
    JAGE_CHECK(platform::write_text(path, core::json::write(animation::clip_to_json(source))));
    assets::Database db{dir.path()};
    JAGE_CHECK(db.open());
    db.scan();
    const auto asset = db.find_path("step.clip.json");
    JAGE_CHECK(asset != nullptr);
    if (!asset) return;
    scripting::bindings::bind_project(dir.path());
    scripting::bindings::bind_assets(&db);
    animation::bind_project(dir.path());
    Fixture f;
    f.world.add(f.child, ecs::type_id<scene::EntityName>());
    f.world.get<scene::EntityName>(f.child)->name = schema::intern("hip");
    const auto doc = document(R"({"id":1,"type":"animation","target":"ship","clips":[{"start_ns":0,"end_ns":100,"clip":")" +
                              asset->id.str() + R"("}]})");
    const auto h = f.stage.prepare(doc, f.settings);
    JAGE_CHECK(h.valid() && f.stage.ready(h) && f.stage.world_matrix(f.child).m[12] == 2);
    JAGE_CHECK(platform::write_text(path, "{}"));
    JAGE_CHECK(f.stage.pause(h, false) && f.stage.world_matrix(f.child).m[12] == 7);
    JAGE_CHECK(f.stage.stop(h));
    animation::bind_project({});
    scripting::bindings::bind_assets(nullptr);
    scripting::bindings::bind_project({});
}

// Bug: a sequence read every take of its models on the thread that starts it, each with its contacts found or solved.
JAGE_TEST(readiness, a_sequence_reads_the_takes_it_names_in_a_job_and_no_other) {
    test::TempDir dir{"jage-prepare-takes", false};
    std::string error;
    JAGE_CHECK(scene::Project::create(dir.path(), "ready", error));
    JAGE_CHECK(platform::write_text(platform::join(dir.path(), "assets/model.settings.json"), R"({"contacts":"find"})"));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(platform::read_file(JAGE_ANIMATION_FIXTURES "/adventurer.glb", bytes) && platform::write_file(platform::join(dir.path(), "assets/body.glb"), bytes));
    assets::Database db{dir.path()};
    JAGE_CHECK(db.open());
    db.scan();
    const auto asset = db.find_path("body.glb");
    std::uint64_t walk = 0;
    if (asset) for (const auto& sub : asset->subassets) if (sub.name == "clip:Walk") walk = sub.id.value;
    JAGE_CHECK(walk != 0);
    if (walk == 0) return;
    scripting::bindings::bind_project(dir.path());
    scripting::bindings::bind_assets(&db);
    animation::bind_project(dir.path());
    {
        const jobs::ScopedStart pool{2};
        // the one worker that takes jobs beside the frame is busy
        std::atomic<bool> held{false}, go{false};
        jobs::run({.fn = [&] { held = true; while (!go) std::this_thread::yield(); }, .background = true});
        while (!held) std::this_thread::yield();
        const auto before = animation::clip_compressions();
        Fixture f;
        const auto h = f.stage.prepare(document(R"({"id":1,"type":"animation","target":"ship","clips":[{"start_ns":0,"end_ns":100,"clip":")" +
                                                assets::AssetId{walk}.str() + R"("}]})"), f.settings);
        JAGE_CHECK(h.valid() && !f.stage.ready(h) && animation::clip_compressions() == before);
        go = true;
        const test::HangDeadline deadline(60.0);
        while (!f.stage.ready(h) && deadline.open()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        animation::Clip clip;
        JAGE_CHECK(f.stage.ready(h) && animation::copy_clip(walk, clip) && clip.name == "Walk" && !clip.markers.empty());
        JAGE_CHECK(animation::clip_compressions() == before + 1);
        JAGE_CHECK(f.stage.stop(h));
    }
    animation::bind_project({});
    scripting::bindings::bind_assets(nullptr);
    scripting::bindings::bind_project({});
}

JAGE_TEST(readiness, a_custom_marker_stops_before_events_beyond_it_and_resumes_without_catch_up) {
    Fixture f;
    const auto doc = document(R"(
        {"id":1,"type":"wait","clips":[{"start_ns":20,"condition":"custom","name":"hatch"}]},
        {"id":2,"type":"action","clips":[{"start_ns":21,"action":"signal","args":{"name":"go"}}]})");
    int calls = 0;
    f.settings.signal = [&](seq::Handle, std::string_view, std::string_view) { ++calls; };
    const auto h = f.stage.play(doc, f.settings);
    f.stage.advance(60, 60);
    JAGE_CHECK(f.stage.time(h) == 20 && calls == 0);
    f.stage.advance(60, 60);
    JAGE_CHECK(f.stage.time(h) == 20 && calls == 0);
    JAGE_CHECK(f.stage.skip(h) && f.stage.time(h) == 100);
    JAGE_CHECK(f.stage.stop(h));
}

JAGE_TEST(readiness, timeout_warns_once_and_seek_and_skip_do_not_wait) {
    Fixture f;
    const auto doc = document(R"({"id":1,"type":"wait","clips":[{"start_ns":5,"condition":"custom","name":"gate","timeout_ns":10}]})");
    const auto h = f.stage.play(doc, f.settings);
    const auto before = core::diagnostic_counts().warning;
    f.stage.advance(8, 8);
    JAGE_CHECK(f.stage.time(h) == 5);
    f.stage.advance(6, 6);
    JAGE_CHECK(f.stage.time(h) == 5 && core::diagnostic_counts().warning == before);
    f.stage.advance(5, 5);
    f.stage.advance(1, 1);
    JAGE_CHECK(f.stage.time(h) > 5 && core::diagnostic_counts().warning == before + 1);
    JAGE_CHECK(f.stage.seek(h, 0) && f.stage.seek(h, 60) && f.stage.time(h) == 60);
    JAGE_CHECK(f.stage.stop(h));
}

JAGE_TEST(readiness, a_scene_wait_uses_the_world_flow_and_handles_time_zero) {
    test::TempDir dir{"jage-scene-wait", false};
    std::string error;
    JAGE_CHECK(scene::Project::create(dir.path(), "ready", error));
    scripting::bindings::bind_project(dir.path());
    Fixture f;
    const auto doc = document(R"({"id":1,"type":"wait","clips":[{"start_ns":0,"condition":"scene_loaded","name":"main"}]})");
    const auto h = f.stage.play(doc, f.settings);
    f.stage.advance(10, 10);
    JAGE_CHECK(f.stage.time(h) == 0);
    std::vector<std::string> issues;
    JAGE_CHECK(scripting::bindings::boot_scenes(f.world, "main", issues));
    f.stage.advance(10, 10);
    JAGE_CHECK(f.stage.time(h) == 10 && f.stage.stop(h));
    scripting::bindings::bind_project({});
}

JAGE_TEST(readiness, resuming_a_prepared_seek_holds_input_until_stop) {
    Fixture f;
    f.settings.hold_input = true;
    const auto doc = document(R"({"id":1,"type":"action","clips":[]})");
    const auto h = f.stage.prepare(doc, f.settings);
    JAGE_CHECK(h.valid() && f.stage.ready(h));
    JAGE_CHECK(f.stage.seek(h, 25) && !scripting::bindings::screen_input_held());
    JAGE_CHECK(f.stage.pause(h, false) && scripting::bindings::screen_input_held());
    JAGE_CHECK(f.stage.time(h) == 25);
    JAGE_CHECK(f.stage.stop(h) && !scripting::bindings::screen_input_held());
}

JAGE_TEST(readiness, prepare_binds_once_without_playing_and_preload_can_cover_the_game) {
    Fixture f;
    auto doc = document(R"({"id":1,"type":"action","clips":[{"start_ns":0,"action":"signal","args":{"name":"go"}}]})");
    doc.root.set("hold_frame", "black");
    bool loaded = false;
    f.settings.ready = [&] { return loaded; };
    int calls = 0;
    f.settings.signal = [&](seq::Handle, std::string_view, std::string_view) { ++calls; };
    auto h = f.stage.prepare(doc, f.settings);
    JAGE_CHECK(h.valid() && !f.stage.ready(h) && !f.stage.black());
    loaded = true;
    f.stage.advance(10, 10);
    JAGE_CHECK(f.stage.ready(h) && f.stage.time(h) == 0 && calls == 0);
    JAGE_CHECK(f.stage.pause(h, false) && calls == 1 && f.stage.stop(h));
    loaded = false;
    h = f.stage.play(doc, f.settings);
    f.stage.advance(80, 80);
    JAGE_CHECK(f.stage.black() && !f.stage.ready(h) && f.stage.time(h) == 0 && calls == 1);
    loaded = true;
    f.stage.advance(3, 3);
    JAGE_CHECK(f.stage.ready(h) && !f.stage.black() && calls == 2);
    JAGE_CHECK(f.stage.stop(h) && !f.stage.ready(h));
}

JAGE_TEST(readiness, simultaneous_custom_conditions_release_in_order_and_rearm_on_rewind) {
    Fixture f;
    const auto doc = document(R"({"id":1,"type":"wait","clips":[
        {"start_ns":7,"condition":"custom","name":"one"},{"start_ns":7,"condition":"custom","name":"two"}]})");
    const auto h = f.stage.play(doc, f.settings);
    f.stage.advance(15, 15);
    JAGE_CHECK(!f.stage.release(h, "other") && f.stage.release(h, "one"));
    f.stage.advance(5, 5);
    JAGE_CHECK(f.stage.time(h) == 7 && f.stage.release(h, "two"));
    f.stage.advance(2, 2);
    JAGE_CHECK(f.stage.time(h) == 9 && f.stage.seek(h, 1));
    f.stage.advance(10, 10);
    JAGE_CHECK(f.stage.time(h) == 7 && f.stage.release(h, "one"));
    JAGE_CHECK(f.stage.stop(h) && !f.stage.release(h, "two"));
}

JAGE_TEST(readiness, a_chunk_wait_without_client_residency_or_a_live_source_continues_with_one_warning) {
    Fixture f;
    const auto doc = document(R"({"id":1,"type":"wait","clips":[{"start_ns":2,"condition":"chunks_resident","binding":"ship"}]})");
    const auto before = core::diagnostic_counts().warning;
    const auto h = f.stage.play(doc, f.settings);
    f.stage.advance(5, 5);
    JAGE_CHECK(f.stage.time(h) == 5 && core::diagnostic_counts().warning == before + 1);
    JAGE_CHECK(f.stage.stop(h));
    streaming::Residency residency;
    f.stage.bind_residency(&residency);
    const auto dead = f.stage.play(doc, f.settings);
    f.stage.advance(5, 5);
    JAGE_CHECK(f.stage.time(dead) == 5 && core::diagnostic_counts().warning == before + 2);
    JAGE_CHECK(f.stage.stop(dead));
    f.stage.bind_residency(nullptr);
}

JAGE_TEST(readiness, an_early_custom_release_is_latched_for_the_next_wait_of_that_name) {
    Fixture f;
    const auto doc = document(R"({"id":1,"type":"wait","clips":[{"start_ns":20,"condition":"custom","name":"dock"}]})");
    const auto h = f.stage.play(doc, f.settings);
    f.stage.advance(5, 5);
    JAGE_CHECK(f.stage.release(h, "dock") && !f.stage.release(h, "dock") && !f.stage.release(h, "other"));
    f.stage.advance(30, 30);
    JAGE_CHECK(f.stage.time(h) == 35);
    JAGE_CHECK(f.stage.stop(h));
}

JAGE_TEST(readiness, a_wait_without_a_timeout_ends_on_real_time_and_releases_every_hold) {
    Fixture f;
    f.settings.hold_input = true;
    unsigned dropped = 0;
    f.settings.drop_holds = [&](seq::Handle) { ++dropped; };
    const auto doc = document(R"({"id":1,"type":"wait","clips":[{"start_ns":5,"condition":"custom","name":"gate"}]})");
    const auto h = f.stage.play(doc, f.settings);
    f.stage.advance(10, 10);
    JAGE_CHECK(f.stage.time(h) == 5 && scripting::bindings::screen_input_held());
    const auto before = core::diagnostic_counts().warning;
    f.stage.advance(0, 29'000'000'000);
    JAGE_CHECK(f.stage.time(h) == 5 && dropped == 0 && scripting::bindings::screen_input_held());
    f.stage.advance(0, 2'000'000'000);
    JAGE_CHECK(dropped == 1 && !scripting::bindings::screen_input_held());
    JAGE_CHECK(core::diagnostic_counts().warning == before + 1);
    f.stage.advance(10, 10);
    JAGE_CHECK(f.stage.time(h) > 5);
    JAGE_CHECK(f.stage.stop(h) && !scripting::bindings::screen_input_held());
}

JAGE_TEST(readiness, a_zero_length_loop_with_a_satisfied_wait_at_zero_returns) {
    test::TempDir dir{"jage-zero-loop", false};
    std::string error;
    JAGE_CHECK(scene::Project::create(dir.path(), "zero", error));
    scripting::bindings::bind_project(dir.path());
    Fixture f;
    f.settings.wrap = seq::Wrap::Loop;
    seq::Document doc;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":0,"frame_rate":30,"tracks":[
        {"id":1,"type":"wait","clips":[{"start_ns":0,"condition":"scene_loaded","name":"main"}]}]})", "zero.sequence.json", doc, error));
    const auto h = f.stage.play(doc, f.settings);
    f.stage.advance(10, 10);
    std::vector<std::string> issues;
    JAGE_CHECK(scripting::bindings::boot_scenes(f.world, "main", issues));
    f.stage.advance(10, 10);
    f.stage.advance(10, 10);
    JAGE_CHECK(f.stage.state(h) == seq::State::Playing && f.stage.time(h) == 0);
    JAGE_CHECK(f.stage.stop(h));
    scripting::bindings::bind_project({});
}

JAGE_TEST(player, a_play_whose_clock_differs_from_its_document_names_both_clocks) {
    Fixture f;
    auto doc = document(R"({"id":1,"type":"action","clips":[]})");
    doc.root.set("clock", "simulation");
    std::string message;
    void* previous_user = nullptr;
    const auto previous_sink = core::diagnostic_sink(&previous_user);
    core::replace_diagnostic_sink([](const core::Diagnostic& d, void* user) { *static_cast<std::string*>(user) += std::string(d.message); },
                                  &message);
    const auto h = f.stage.play(doc, f.settings);
    core::replace_diagnostic_sink(previous_sink, previous_user);
    JAGE_CHECK(!h.valid() && message.find("clock is simulation") != std::string::npos &&
               message.find("presentation") != std::string::npos);
}

JAGE_TEST(player, finished_one_shot_plays_leave_the_play_list_once_delivered) {
    Fixture f;
    const auto doc = document(R"({"id":1,"type":"action","clips":[{"start_ns":10,"action":"signal","args":{"name":"go"}}]})");
    unsigned finished = 0;
    f.settings.finished = [&](seq::Handle, seq::Result) { ++finished; };
    std::vector<seq::Handle> handles;
    for (int i = 0; i < 64; ++i) handles.push_back(f.stage.play(doc, f.settings));
    f.settings.wrap = seq::Wrap::Hold;
    const auto held = f.stage.play(doc, f.settings);
    f.stage.advance(200, 200);
    JAGE_CHECK(finished == 65 && f.stage.state(held) == seq::State::Held);
    JAGE_CHECK(std::ranges::all_of(handles, [&](seq::Handle h) { return f.stage.state(h) == seq::State::Invalid; }));
    JAGE_CHECK(f.stage.stop(held) && finished == 65);
}

void nudge(const seq::ActionCall& call, void*) {
    const auto target = call.binding(call.args.find("target")->as_string());
    if (auto* t = call.world ? call.world->get<scene::Transform>(target) : nullptr) t->position.y += 1;
}
const seq::Parameter nudged[] = {{"target", schema::Kind::EntityRef, {}, "The entity to move."}};
JAGE_SEQUENCE_ACTION("test.nudge", nudged, seq::Shape::Instant, seq::Tier::Presentation, false, false, nudge);
int entered = 0;
void enter(const seq::ActionCall& call, void*) { entered += call.phase == seq::Phase::Enter; }
JAGE_SEQUENCE_ACTION("test.enter", {}, seq::Shape::Span, seq::Tier::Presentation, false, false, enter);

JAGE_TEST(player, an_action_moves_the_entity_its_binding_name_resolves_to_in_its_own_scope) {
    Fixture f;
    entered = 0;
    const auto parent = document(R"(
        {"id":1,"type":"sequence","clips":[{"start_ns":20,"end_ns":60,"sequence":"0000000000000002","bindings":{"prop":"ship"}}]},
        {"id":2,"type":"action","clips":[{"start_ns":10,"action":"test.nudge","args":{"target":"ship"}}]})");
    const auto child = document(R"({"id":1,"type":"action","clips":[{"start_ns":10,"action":"test.nudge","args":{"target":"prop"}}]})",
        R"([{"name":"prop","kind":"runtime"}])");
    auto settings = f.settings;
    settings.load = [&](seq::SequenceRef ref, seq::Document& out, std::string&) {
        out = child;
        return ref.id == 2;
    };
    const auto h = f.stage.play(parent, settings);
    f.stage.advance(99, 99);
    JAGE_CHECK(f.world.get_read<scene::Transform>(f.ship)->position.y == 2);
    JAGE_CHECK(f.stage.binding(h, "ship") == f.ship && !f.stage.binding(h, "prop").valid());
    JAGE_CHECK(f.stage.binding(h, "prop", 1) == f.ship);
    JAGE_CHECK(f.stage.stop(h));
}

JAGE_TEST(player, a_span_starting_at_a_nested_window_end_is_left_out_without_a_warning) {
    Fixture f;
    entered = 0;
    const auto parent = document(R"({"id":1,"type":"sequence","clips":[{"start_ns":20,"end_ns":60,"sequence":"0000000000000002"}]})");
    const auto child = document(R"({"id":1,"type":"action","clips":[{"start_ns":40,"end_ns":60,"action":"test.enter"}]})", "[]");
    auto settings = f.settings;
    settings.load = [&](seq::SequenceRef, seq::Document& out, std::string&) {
        out = child;
        return true;
    };
    const auto warnings = core::diagnostic_counts().warning;
    const auto h = f.stage.play(parent, settings);
    f.stage.advance(99, 99);
    JAGE_CHECK(h.valid() && entered == 0 && core::diagnostic_counts().warning == warnings);
    JAGE_CHECK(f.stage.stop(h));
}

int shown = 0;
void shown_action(const seq::ActionCall&, void*) { ++shown; }
JAGE_SEQUENCE_ACTION("test.shown", {}, seq::Shape::Instant, seq::Tier::Presentation, false, false, shown_action);

JAGE_TEST(player, a_fixed_director_presents_at_step_plus_alpha_without_a_second_world_write) {
    Fixture f;
    shown = 0;
    (void)f.world.create<replication::NetTime>();
    auto doc = document(R"(
        {"id":1,"type":"transform","target":"ship","position":[{"t":0,"v":[0,0,0]},{"t":100,"v":[8,0,0]}]},
        {"id":2,"type":"activation","target":"ship","mode":"visible","clips":[{"start_ns":50,"end_ns":90}]},
        {"id":3,"type":"action","clips":[{"action":"test.shown","start_ns":50}]})");
    doc.root.set("clock", "simulation");
    seq::register_sequence(f.world, seq::SequenceRef{451}, doc);
    const auto owner = f.world.create<seq::SequenceDirector>();
    auto& d = *f.world.get<seq::SequenceDirector>(owner);
    d.clock = seq::Clock::Simulation;
    d.sequence.id = 451;
    d.play_on_start = true;
    d.rate = 0.000001;
    d.bindings.push_back({schema::intern("ship"), schema::EntityRef{f.ship.id()}});
    f.sim.step_once();
    const auto* fixed = f.world.get_read<seq::SequencePlayer>(owner);
    JAGE_CHECK(fixed && fixed->time_ns == 33);
    f.sim.predict(1);
    fixed = f.world.get_read<seq::SequencePlayer>(owner);
    JAGE_CHECK(fixed && fixed->time_ns == 33);
    const auto hash = ecs::world_hash(f.world);
    f.sim.present(0, 0);
    JAGE_CHECK(f.stage.hidden(f.ship) && shown == 0);
    f.sim.present(0, 0.75);
    JAGE_CHECK(!f.stage.hidden(f.ship) && shown == 1);
    f.sim.present(0, 0.75);
    JAGE_CHECK(ecs::world_hash(f.world) == hash && shown == 1);
    f.sim.run(3);
    f.sim.present(0, 0);
    JAGE_CHECK(!f.stage.hidden(f.ship));
    *f.world.get<seq::SequencePlayer>(owner) = {};
    f.sim.step_once();
    f.sim.present(0, 0);
    JAGE_CHECK(f.stage.hidden(f.ship) && shown == 1);
    f.sim.present(0, 0.75);
    JAGE_CHECK(!f.stage.hidden(f.ship) && shown == 2);
}

JAGE_TEST(player, a_simulation_director_presents_shots_letterbox_poses_and_subtitles) {
    namespace an = jage::animation;
    Fixture f;
    f.world.add(f.child, ecs::type_id<scene::EntityName>());
    f.world.get<scene::EntityName>(f.child)->name = schema::intern("hip");
    an::ClipSource source;
    source.name = "lean";
    source.duration = 1;
    auto& hip = source.bones.emplace_back();
    hip.bone = "hip";
    hip.has_t = true;
    hip.t[0].keys = {{0, 6}};
    hip.t[1].keys = {{0, 0}};
    hip.t[2].keys = {{0, 0}};
    an::register_clip(41, an::compress(source));
    const auto camera = f.world.create<scene::Transform, seq::VirtualCamera>();
    f.world.get<scene::Transform>(camera)->position.x = 5;
    (void)scene::TransformSystem{}.update(f.world);
    std::string caption;
    seq::SubtitleSettings presenter;
    presenter.changed = [&](std::string_view line, std::string_view) { caption = line; };
    seq::set_subtitles(presenter);
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"clock":"simulation","duration_ns":1000000000,
        "frame_rate":30,"letterbox":{"aspect":2.0},"bindings":[{"name":"ship","kind":"runtime"},{"name":"cam","kind":"runtime"}],
        "tracks":[{"id":1,"type":"camera","clips":[{"start_ns":0,"end_ns":1000000000,"camera":"cam"}]},
        {"id":2,"type":"animation","target":"ship","clips":[{"start_ns":0,"end_ns":1000000000,"clip":"0000000000000029"}]},
        {"id":3,"type":"subtitle","cues":[{"start_ns":0,"end_ns":1000000000,"term":"launch","speaker":"crew"}]}]})",
        "fixed.sequence.json", doc, error));
    JAGE_CHECK(doc.issues.empty());
    seq::register_sequence(f.world, seq::SequenceRef{452}, doc);
    const auto owner = f.world.create<seq::SequenceDirector>();
    auto& d = *f.world.get<seq::SequenceDirector>(owner);
    d.clock = seq::Clock::Simulation;
    d.sequence.id = 452;
    d.play_on_start = true;
    d.rate = 1;
    d.bindings.push_back({schema::intern("ship"), schema::EntityRef{f.ship.id()}});
    d.bindings.push_back({schema::intern("cam"), schema::EntityRef{camera.id()}});
    renderer::ExtractedCamera base;
    base.valid = true;
    f.sim.step_once();
    f.sim.present(0, 0.5);
    const auto view = f.stage.view(base);
    JAGE_CHECK(view.active && view.position.x == 5 && renderer::letterbox_height(view, 160, 120) > 0);
    JAGE_CHECK(std::abs(f.stage.world_matrix(f.child).m[12] - 6) < 0.001f);
    JAGE_CHECK(caption == "launch");
    seq::set_subtitles({});
}

JAGE_TEST(player, a_split_animation_clip_resumes_its_pose_at_the_cut) {
    namespace an = jage::animation;
    Fixture f;
    f.world.add(f.child, ecs::type_id<scene::EntityName>());
    f.world.get<scene::EntityName>(f.child)->name = schema::intern("hip");
    an::ClipSource source;
    source.name = "walk";
    source.duration = 1;
    source.root_bone = "hip";
    auto& hip = source.bones.emplace_back();
    hip.bone = "hip";
    hip.has_t = true;
    hip.t[0].keys = {{0, 0, 4, 4}, {1, 4, 4, 4}};
    hip.t[1].keys = {{0, 0}};
    hip.t[2].keys = {{0, 0}};
    an::register_clip(41, an::compress(source));
    const auto doc = [](std::string_view clips) {
        seq::Document out;
        std::string error;
        JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":30,
            "bindings":[{"name":"ship","kind":"runtime"}],"tracks":[{"id":1,"type":"animation","target":"ship","clips":[)" +
            std::string(clips) + "]}]}", "walk.sequence.json", out, error));
        JAGE_CHECK(out.issues.empty());
        return out;
    };
    const auto pose = [&](const seq::Document& d, std::int64_t t) {
        const auto h = f.stage.play(d, f.settings);
        JAGE_CHECK(h.valid() && f.stage.seek(h, t));
        const auto x = f.stage.world_matrix(f.child).m[12];
        JAGE_CHECK(f.stage.stop(h));
        return x;
    };
    const auto whole = doc(R"({"start_ns":0,"end_ns":1000000000,"clip":"0000000000000029"})");
    const auto split = doc(R"({"start_ns":0,"end_ns":500000000,"clip":"0000000000000029"},
        {"start_ns":500000000,"end_ns":1000000000,"clip":"0000000000000029","offset_ns":500000000})");
    const auto left = pose(split, 499999999), right = pose(split, 500000000);
    JAGE_CHECK(std::abs(left - 2) < 0.001f && std::abs(right - left) < 0.001f);
    JAGE_CHECK(std::abs(pose(split, 750000000) - pose(whole, 750000000)) < 0.001f);
}

JAGE_TEST(player, a_split_nested_sequence_continues_its_timeline_at_the_cut) {
    Fixture f;
    const auto child = document(R"({"id":1,"type":"transform","target":"prop","position":[{"t":0,"v":[0,0,0]},{"t":100,"v":[10,0,0]}]})",
        R"([{"name":"prop","kind":"runtime"}])");
    const auto whole = document(R"({"id":1,"type":"sequence","clips":[
        {"start_ns":0,"end_ns":100,"sequence":"0000000000000002","bindings":{"prop":"ship"}}]})");
    const auto split = document(R"({"id":1,"type":"sequence","clips":[
        {"start_ns":0,"end_ns":50,"sequence":"0000000000000002","bindings":{"prop":"ship"}},
        {"start_ns":50,"end_ns":100,"sequence":"0000000000000002","bindings":{"prop":"ship"},"offset_ns":50}]})");
    auto settings = f.settings;
    settings.load = [&](seq::SequenceRef, seq::Document& out, std::string&) {
        out = child;
        return true;
    };
    const auto x = [&](const seq::Document& d, std::int64_t t) {
        const auto h = f.stage.play(d, settings);
        JAGE_CHECK(h.valid() && f.stage.seek(h, t));
        const auto value = f.stage.world_matrix(f.ship).m[12];
        JAGE_CHECK(f.stage.stop(h));
        return value;
    };
    JAGE_CHECK(std::abs(x(split, 49) - 4.9f) < 0.001f && std::abs(x(split, 50) - 5) < 0.001f);
    JAGE_CHECK(x(split, 80) == x(whole, 80));
}

JAGE_TEST(player, deck_sequence_samples_five_skinned_actors_and_twenty_tracks_without_allocating) {
    constexpr std::uint64_t id = 0x4a4147455351454e;
    animation::Clip clip;
    clip.name = "project clip";
    animation::register_clip(id, clip);
    static test_alloc::Allocations allocations;
    const auto sample = seq::detail::measure_sequence("mix", 64, {test_alloc::start, [] { allocations = test_alloc::stop(); }});
    JAGE_CHECK(sample.valid && sample.tracks == 20 && sample.mean_ns > 0);
    JAGE_CHECK(animation::copy_clip(id, clip) && clip.name == "project clip");
    if (test_alloc::counts()) {
        std::printf("    64 warm frames: %llu allocations, %llu bytes\n", static_cast<unsigned long long>(allocations.thread_count),
                    static_cast<unsigned long long>(allocations.thread_bytes));
        JAGE_CHECK(allocations.thread_count == 0);
    } else std::printf("    %s\n", test_alloc::not_counted());
}

}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
