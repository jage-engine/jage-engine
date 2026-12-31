#include "jage/sequencer/simulation.hpp"

#include <cmath>

#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sequencer/registry.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#ifdef JAGE_SEQUENCE_PROJECT_TEST
#include "jage/scripting/bindings.hpp"
#endif

struct SequenceProbe { float value = 5; };
JAGE_COMPONENT(SequenceProbe, 1) { b.internal(); JAGE_FIELD(value); }

namespace {
using namespace jage;
namespace seq = sequencer;
using Entity = ecs::Entity;
int hits = 0;
void count(const seq::ActionCall&, void*) { ++hits; }
JAGE_SEQUENCE_ACTION("test.impact", {}, seq::Shape::Instant, seq::Tier::Simulation, false, false, count);
void push(const seq::ActionCall& call, void*) {
    const auto target = call.binding(call.args.find("target")->as_string());
    if (auto* probe = call.world ? call.world->get<SequenceProbe>(target) : nullptr) probe->value += 1;
}
const seq::Parameter pushed[] = {{"target", schema::Kind::EntityRef, {}, "The entity to push."}};
JAGE_SEQUENCE_ACTION("test.push", pushed, seq::Shape::Instant, seq::Tier::Simulation, false, false, push);

struct Fixture {
    ecs::World world;
    sim::Simulation sim{world, 10};
    Entity actor = world.create<scene::Transform, SequenceProbe>();
    Entity director = world.create<seq::SequenceDirector>();
    bool setup(std::string_view tracks, std::uint64_t id = 1, std::string_view bindings = R"([{"kind":"runtime","name":"ship"}])") {
        const auto text = R"({"format":"jage-sequence","version":1,"clock":"simulation","duration_ns":1000000000,
            "frame_rate":30,"bindings":)" + std::string(bindings) + R"(,"tracks":[)" + std::string(tracks) + "]}";
        seq::Document doc;
        std::string error;
        if (!seq::load_document(text, "world.sequence.json", doc, error) || !doc.issues.empty()) return false;
        seq::register_sequence(world, seq::SequenceRef{id}, doc);
        auto* d = world.get<seq::SequenceDirector>(director);
        d->clock = seq::Clock::Simulation;
        d->play_on_start = true;
        d->sequence.id = id;
        d->bindings.push_back({schema::intern("ship"), schema::EntityRef{actor.id()}});
        return true;
    }
};

JAGE_TEST(determinism, one_step_writes_world_tracks_and_prediction_cannot_repeat_them) {
    Fixture f;
    hits = 0;
    JAGE_CHECK(f.setup(R"(
        {"id":1,"type":"transform","target":"ship","position":[{"t":0,"v":[0,0,0]},{"t":1000000000,"v":[10,0,0]}]},
        {"id":2,"type":"property","target":"ship","path":"SequenceProbe.value","after":"restore","keys":[{"t":0,"v":17}]},
        {"id":3,"type":"action","clips":[{"action":"signal","start_ns":0,"args":{"name":"go","payload":"ship"}},
             {"action":"test.impact","start_ns":100000000}]},
        {"id":4,"type":"activation","mode":"enabled","target":"ship","clips":[{"start_ns":200000000,"end_ns":900000000}]})"));
    f.sim.step_once();
    const auto* p = f.world.get_read<seq::SequencePlayer>(f.director);
    JAGE_CHECK(p && p->time_ns == 100000000 && !f.world.enabled(f.actor));
    JAGE_CHECK(f.world.get_read<scene::Transform>(f.actor)->position.x == 1);
    JAGE_CHECK(f.world.get_read<SequenceProbe>(f.actor)->value == 17);
    const auto signals = seq::signals(f.world);
    JAGE_CHECK(signals.size() == 1 && schema::intern_text(signals[0].name) == "go" &&
               schema::intern_text(signals[0].payload) == "ship" && signals[0].director.id == f.director.id() && signals[0].step == 1);
    JAGE_CHECK(seq::simulation_actions(f.world).size() == 1 && hits == 1);
    f.sim.predict(1);
    p = f.world.get_read<seq::SequencePlayer>(f.director);
    JAGE_CHECK(p && p->time_ns == 100000000 && hits == 1);
    f.sim.step_once();
    JAGE_CHECK(f.world.enabled(f.actor) && seq::signals(f.world).empty() && hits == 1);
    f.sim.run(8);
    JAGE_CHECK(f.world.get_read<SequenceProbe>(f.actor)->value == 5 && !f.world.enabled(f.actor));
    JAGE_CHECK(f.world.get_read<scene::Transform>(f.actor)->position.x == 10);
}

#ifdef JAGE_SEQUENCE_PROJECT_TEST
JAGE_TEST(determinism, a_director_reads_its_document_from_the_bound_project_without_the_presentation_library) {
    test::TempDir temp{"jage-sim-project", false};
    const auto& root = temp.path();
    std::string error;
    JAGE_CHECK(scene::Project::create(root, "simulation", error));
    constexpr auto text = R"({"format":"jage-sequence","version":1,"clock":"simulation","duration_ns":1000000000,"frame_rate":30,
        "bindings":[{"kind":"runtime","name":"ship"}],"tracks":[{"id":1,"type":"transform","target":"ship",
        "position":[{"t":0,"v":[0,0,0]},{"t":1000000000,"v":[10,0,0]}]}]})";
    seq::Document doc;
    JAGE_CHECK(seq::load_document(text, "move.sequence.json", doc, error) && doc.issues.empty());
    JAGE_CHECK(platform::write_text(platform::join(root, "assets/move.sequence.json"), seq::write_document(doc)));
    assets::Database database(root);
    JAGE_CHECK(database.open());
    database.scan();
    const auto asset = database.find_path("move.sequence.json");
    JAGE_CHECK(asset != nullptr);
    if (!asset) return;
    scripting::bindings::bind_assets(&database);
    struct Unbind { ~Unbind() { scripting::bindings::bind_assets(nullptr); } } unbind;
    Fixture f;
    auto* d = f.world.get<seq::SequenceDirector>(f.director);
    d->clock = seq::Clock::Simulation;
    d->play_on_start = true;
    d->sequence.id = asset->id.value;
    d->bindings.push_back({schema::intern("ship"), schema::EntityRef{f.actor.id()}});
    f.sim.step_once();
    const auto* p = f.world.get_read<seq::SequencePlayer>(f.director);
    JAGE_CHECK(p && p->time_ns == 100000000);
    JAGE_CHECK(f.world.get_read<scene::Transform>(f.actor)->position.x == 1);
}
#endif

JAGE_TEST(determinism, nested_world_root_motion_pauses_and_reverses) {
    Fixture f;
    animation::Clip clip;
    clip.duration = 1;
    clip.sample_rate = 1;
    clip.frames = 2;
    clip.motion = {{{0,0,0},{}}, {{4,0,0},{}}};
    animation::register_clip(31, clip);
    JAGE_CHECK(f.setup(R"({"id":1,"type":"animation","target":"ship","clips":[
        {"clip":"000000000000001f","start_ns":0,"end_ns":1000000000,"root_motion":"world"}]})", 2));
    JAGE_CHECK(f.setup(R"({"id":2,"type":"sequence","clips":[{"sequence":"0000000000000002","start_ns":100000000,
        "end_ns":1000000000,"bindings":{"ship":"ship"}}]})"));
    f.sim.run(6);
    auto* player = f.world.get<seq::SequencePlayer>(f.director);
    JAGE_CHECK(player && std::abs(f.world.get_read<scene::Transform>(f.actor)->position.x - 2) < 1e-5f);
    if (!player) return;
    player->paused = true;
    f.sim.run(2);
    JAGE_CHECK(f.world.get_read<seq::SequencePlayer>(f.director)->time_ns == 600000000);
    f.world.get<seq::SequencePlayer>(f.director)->paused = false;
    f.world.get<seq::SequenceDirector>(f.director)->rate = -0.5;
    f.sim.run(4);
    JAGE_CHECK(std::abs(f.world.get_read<scene::Transform>(f.actor)->position.x - 1.2f) < 1e-5f);
}

// A far Flat world: the keys are world coordinates, the ship's Transform is relative to the origin and its WorldPosition goes along.
JAGE_TEST(determinism, a_track_places_a_root_by_the_worlds_coordinates_under_a_moved_origin) {
    Fixture f;
    animation::Clip clip;
    clip.duration = 1;
    clip.sample_rate = 1;
    clip.frames = 2;
    clip.motion = {{{0,0,0},{}}, {{0,0,4},{}}};
    animation::register_clip(34, clip);
    const auto origin = f.world.create<scene::SceneOrigin>();
    f.world.get<scene::SceneOrigin>(origin)->space = scene::WorldSpace::Flat;
    f.world.get<scene::SceneOrigin>(origin)->ecef = {40960, 0, 0};
    const auto buoy = f.world.create<scene::Transform>();
    JAGE_CHECK(f.world.add(f.actor, ecs::type_id<scene::WorldPosition>()));
    JAGE_CHECK(f.setup(R"({"id":1,"type":"transform","target":"ship","position":[{"t":0,"v":[41000,0,0]},{"t":1000000000,"v":[41010,0,0]}]},
        {"id":2,"type":"transform","target":"buoy","position":[{"t":0,"v":[41000,0,8]},{"t":1000000000,"v":[41010,0,8]}]},
        {"id":3,"type":"animation","target":"sail","clips":[{"clip":"0000000000000022","start_ns":0,"end_ns":1000000000,"root_motion":"world"}]})", 1,
        R"([{"kind":"runtime","name":"ship"},{"kind":"runtime","name":"buoy"},{"kind":"runtime","name":"sail"}])"));
    const auto sail = f.world.create<scene::Transform, scene::WorldPosition>();
    f.world.get<scene::WorldPosition>(sail)->ecef = {41000, 0, 0};
    f.world.get<scene::Transform>(sail)->position = {40, 0, 0};
    auto* d = f.world.get<seq::SequenceDirector>(f.director);
    d->bindings.push_back({schema::intern("buoy"), schema::EntityRef{buoy.id()}});
    d->bindings.push_back({schema::intern("sail"), schema::EntityRef{sail.id()}});
    f.sim.run(5);
    const auto* ship = f.world.get_read<scene::WorldPosition>(f.actor);
    JAGE_CHECK(std::abs(ship->ecef.x - 41005) < 5e-3 && std::abs(f.world.get_read<scene::Transform>(f.actor)->position.x - 45) < 5e-3f);
    JAGE_CHECK(std::abs(f.world.get_read<scene::Transform>(buoy)->position.x - 45) < 5e-3f);
    const auto* sailed = f.world.get_read<scene::WorldPosition>(sail);
    JAGE_CHECK(std::abs(sailed->ecef.z - 2) < 1e-4 && sailed->ecef.x == 41000);
}

JAGE_TEST(determinism, a_split_nested_sequence_continues_its_world_track_at_the_cut) {
    Fixture f;
    JAGE_CHECK(f.setup(R"({"id":1,"type":"transform","target":"ship","position":[{"t":0,"v":[0,0,0]},{"t":1000000000,"v":[10,0,0]}]})", 2));
    JAGE_CHECK(f.setup(R"({"id":2,"type":"sequence","clips":[
        {"sequence":"0000000000000002","start_ns":0,"end_ns":500000000,"bindings":{"ship":"ship"}},
        {"sequence":"0000000000000002","start_ns":500000000,"end_ns":1000000000,"offset_ns":500000000,"bindings":{"ship":"ship"}}]})"));
    f.sim.run(5);
    JAGE_CHECK(std::abs(f.world.get_read<scene::Transform>(f.actor)->position.x - 5) < 1e-5f);
    f.sim.step_once();
    JAGE_CHECK(std::abs(f.world.get_read<scene::Transform>(f.actor)->position.x - 6) < 1e-5f);
}

JAGE_TEST(determinism, reversing_a_turn_and_stride_in_one_step_undoes_the_stride_first) {
    Fixture f;
    animation::Clip clip;
    clip.duration = 0.1f;
    clip.sample_rate = 10;
    clip.frames = 2;
    clip.motion = {{{0,0,0},{}}, {{0,0,0},{0,1,0,0}}};
    animation::register_clip(32, clip);
    clip.motion.back() = {{2,0,0},{}};
    animation::register_clip(33, clip);
    JAGE_CHECK(f.setup(R"({"id":1,"type":"animation","target":"ship","clips":[
        {"clip":"0000000000000020","start_ns":0,"end_ns":100000000,"root_motion":"world"},
        {"clip":"0000000000000021","start_ns":100000000,"end_ns":200000000,"root_motion":"world"}]})"));
    f.world.get<seq::SequenceDirector>(f.director)->rate = 2;
    f.sim.step_once();
    JAGE_CHECK(std::abs(f.world.get_read<scene::Transform>(f.actor)->position.x + 2) < 1e-5f);
    f.world.get<seq::SequenceDirector>(f.director)->rate = -2;
    f.sim.step_once();
    JAGE_CHECK(std::abs(f.world.get_read<scene::Transform>(f.actor)->position.x) < 1e-5f);
}

JAGE_TEST(determinism, activation_spawns_a_subtree_on_the_step_and_releases_it_at_the_end) {
    Fixture f;
    const auto prefab = f.world.create<scene::Transform>();
    const auto child = f.world.create<scene::Transform>();
    JAGE_CHECK(ecs::set_parent(f.world, child, prefab));
    seq::register_prefab(f.world, 16, prefab);
    JAGE_CHECK(f.setup(R"({"id":1,"type":"activation","mode":"spawn","target":"ship","clips":[
        {"start_ns":100000000,"end_ns":300000000,"prefab":"0000000000000010"}]})"));
    f.sim.step_once();
    const auto children = ecs::children_of(f.world, f.actor);
    JAGE_CHECK(children.size() == 1 && ecs::children_of(f.world, Entity::from_id(children.front().id)).size() == 1);
    f.sim.run(2);
    JAGE_CHECK(ecs::children_of(f.world, f.actor).empty() && f.world.alive(child));
}

JAGE_TEST(determinism, sequence_mix_matches_by_step_and_after_mid_scene_restore) {
    const bool running = jobs::started();
    const auto previous = jobs::worker_count();
    std::vector<std::uint64_t> hashes;
    std::shared_ptr<const ecs::Snapshot> snap;
    for (unsigned workers : {1u, 2u, 4u, 8u, 0u}) {
        if (jobs::started()) jobs::stop();
        jobs::start(workers);
        ecs::World w;
        sim::Simulation sim(w, 30);
        std::string error;
        auto scene = sim::create_scenario("sequence-mix", sim, w, 7, 24, error);
        JAGE_CHECK(scene != nullptr);
        if (!scene) break;
        for (std::size_t tick = 0; tick < 97; ++tick) {
            sim.step_once();
            const auto hash = ecs::world_hash(w);
            if (workers == 1) hashes.push_back(hash);
            else JAGE_CHECK(hashes[tick] == hash);
            if (workers == 1 && tick == 38) {
                std::vector<std::uint8_t> bytes;
                JAGE_CHECK(sim::capture(sim, scene.get(), bytes, error));
                snap = ecs::Snapshot::open(std::move(bytes), error);
                JAGE_CHECK(snap != nullptr);
            }
        }
        if (!snap) break;
        ecs::World restored;
        sim::Simulation other(restored, 30);
        auto state = sim::restore_scenario(snap, other, restored, error);
        JAGE_CHECK(state && other.step() == 39);
        if (state) for (std::size_t i = 39; i < hashes.size(); ++i) {
            other.step_once();
            JAGE_CHECK(ecs::world_hash(restored) == hashes[i]);
        }
    }
    jobs::stop();
    if (running) jobs::start(previous);
}
JAGE_TEST(determinism, a_simulation_action_moves_the_entity_its_binding_name_resolves_to) {
    Fixture f;
    const auto other = f.world.create<SequenceProbe>();
    JAGE_CHECK(f.setup(R"({"id":1,"type":"action","clips":[{"action":"test.push","start_ns":0,"args":{"target":"ship"}},
        {"action":"test.push","start_ns":100000000,"args":{"target":"none"}}]})"));
    f.sim.run(2);
    JAGE_CHECK(f.world.get_read<SequenceProbe>(f.actor)->value == 6 && f.world.get_read<SequenceProbe>(other)->value == 5);
    JAGE_CHECK(seq::simulation_binding(f.world.id(), f.director, 0, "ship") == f.actor);
    JAGE_CHECK(!seq::simulation_binding(f.world.id(), f.director, 0, "none").valid());
}

JAGE_TEST(determinism, a_presentation_document_on_a_simulation_director_names_both_clocks) {
    Fixture f;
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":30,"tracks":[]})",
                                  "shown.sequence.json", doc, error));
    seq::register_sequence(f.world, seq::SequenceRef{9}, doc);
    auto* d = f.world.get<seq::SequenceDirector>(f.director);
    d->clock = seq::Clock::Simulation;
    d->play_on_start = true;
    d->sequence.id = 9;
    std::string message;
    void* previous_user = nullptr;
    const auto previous_sink = core::diagnostic_sink(&previous_user);
    core::replace_diagnostic_sink([](const core::Diagnostic& diagnostic, void* user) {
        *static_cast<std::string*>(user) += std::string(diagnostic.message) + "\n";
    }, &message);
    f.sim.step_once();
    core::replace_diagnostic_sink(previous_sink, previous_user);
    JAGE_CHECK(message.find("clock is presentation") != std::string::npos && message.find("simulation") != std::string::npos);
}

JAGE_TEST(determinism, signals_and_actions_of_every_step_in_one_frame_reach_the_reader) {
    Fixture f;
    JAGE_CHECK(f.setup(R"({"id":1,"type":"action","clips":[{"action":"signal","start_ns":0,"args":{"name":"a"}},
        {"action":"signal","start_ns":150000000,"args":{"name":"b"}},{"action":"test.impact","start_ns":0},
        {"action":"test.impact","start_ns":150000000}]})"));
    JAGE_CHECK(f.sim.frame(200'000'000).steps == 2);
    const auto signals = seq::signals(f.world);
    JAGE_CHECK(signals.size() == 2 && schema::intern_text(signals[0].name) == "a" && schema::intern_text(signals[1].name) == "b");
    JAGE_CHECK(signals.size() == 2 && signals[0].step == 1 && signals[1].step == 2);
    JAGE_CHECK(seq::simulation_actions(f.world).size() == 2);
    (void)f.sim.frame(100'000'000);
    JAGE_CHECK(seq::signals(f.world).empty());
}

JAGE_TEST(determinism, a_run_restored_mid_sequence_matches_the_continuous_run_after_a_target_gains_a_component) {
    struct Run {
        Fixture f;
        Entity cargo = f.world.create<scene::Transform>();
        bool setup() {
            f.world.get<seq::SequenceDirector>(f.director)->bindings.push_back({schema::intern("cargo"), schema::EntityRef{cargo.id()}});
            return f.setup(R"({"id":1,"type":"property","target":"cargo","path":"SequenceProbe.value","after":"restore",
                "keys":[{"t":0,"v":9}]},{"id":2,"type":"property","target":"ship","path":"SequenceProbe.value","after":"restore",
                "keys":[{"t":0,"v":17}]})", 1, R"([{"kind":"runtime","name":"ship"},{"kind":"runtime","name":"cargo"}])");
        }
    };
    Run continuous;
    JAGE_CHECK(continuous.setup());
    std::vector<std::uint64_t> hashes;
    std::vector<std::uint8_t> bytes;
    std::string error;
    for (int step = 1; step <= 14; ++step) {
        continuous.f.sim.step_once();
        if (step == 3) continuous.f.world.add(continuous.cargo, ecs::type_id<SequenceProbe>());
        if (step == 5) JAGE_CHECK(ecs::capture(continuous.f.world, bytes, error));
        hashes.push_back(ecs::world_hash(continuous.f.world));
    }
    JAGE_CHECK(continuous.f.world.get_read<SequenceProbe>(continuous.cargo)->value == 5);
    JAGE_CHECK(continuous.f.world.get_read<SequenceProbe>(continuous.f.actor)->value == 5);
    const auto snap = ecs::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (!snap) return;
    Run restored;
    JAGE_CHECK(restored.setup() && ecs::restore(restored.f.world, *snap, error));
    for (int step = 6; step <= 14; ++step) {
        restored.f.sim.step_once();
        JAGE_CHECK(ecs::world_hash(restored.f.world) == hashes[static_cast<std::size_t>(step - 1)]);
    }
}

}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
