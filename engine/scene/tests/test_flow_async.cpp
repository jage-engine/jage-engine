#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace sc = jage::scene;
namespace ecs = jage::ecs;
namespace jobs = jage::jobs;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace s = jage::schema;

namespace {

j::Value transform_at(float x) {
    sc::Transform t;
    t.position.x = x;
    return s::to_json(*s::find_type("Transform"), &t, sc::scene_ref_codec());
}

// A project with the prefab "tree" (two entities) and scenes of `roots` objects with a child each plus `trees` instances.
struct Fixture {
    jage::test::TempDir root_dir;
    std::string root;
    sc::Project project;
    explicit Fixture(const char* tag) : root_dir(tag, false), root(root_dir.path()) {
        std::string error;
        JAGE_CHECK(sc::Project::create(root, "flow", error) && project.open(root, error));
        (void)project.add_document("tree", "prefab");
        sc::Document tree;
        tree.set_name("tree");
        tree.set_prefab(true);
        sc::Entity& trunk = tree.create("Trunk", {});
        trunk.components["Transform"] = transform_at(0.0f);
        const sc::LocalId trunk_id = trunk.id;
        tree.create("Crown", trunk_id).components["Transform"] = transform_at(2.0f);
        std::vector<sc::Issue> issues;
        JAGE_CHECK(tree.save(scene_dir(project, "tree"), issues));
    }
    ~Fixture() = default;
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
    void scene(const char* name, int roots, int trees, bool persistent = false) {
        (void)project.add_document(name, "scene", false, persistent);
        sc::Document d;
        d.set_name(name);
        for (int i = 0; i < roots; ++i) {
            sc::Entity& e = d.create("object-" + std::to_string(i), {});
            e.components["Transform"] = transform_at(static_cast<float>(i));
            const sc::LocalId id = e.id;
            d.create("part-" + std::to_string(i), id).components["Transform"] = transform_at(static_cast<float>(i) + 0.5f);
        }
        for (int i = 0; i < trees; ++i) {
            sc::Entity& e = d.create("tree-" + std::to_string(i), {});
            e.components["Transform"] = transform_at(static_cast<float>(100 + i));
            e.prefab = std::make_unique<sc::PrefabInstance>();
            e.prefab->path = "prefabs/tree";
        }
        std::vector<sc::Issue> issues;
        JAGE_CHECK(d.save(scene_dir(project, name), issues));
    }
    void save() {
        std::string error;
        JAGE_CHECK(project.save(error));
    }
};

std::vector<sc::SceneEvent> events_of(sc::SceneManager& flow) { return flow.take_events(); }

bool is(const sc::SceneEvent& e, sc::SceneEventKind kind, sc::SceneHandle scene, sc::SceneHandle previous = {}) {
    return e.kind == kind && e.scene == scene && (kind != sc::SceneEventKind::ActiveChanged || e.previous == previous);
}

}  // namespace

JAGE_TEST(flow_async, progress_follows_the_object_files_read_and_the_roots_expanded) {
    Fixture fx("flow-progress");
    fx.scene("forest", 6, 2);
    fx.save();
    // the loader's steps: before the first and after each object file, then after each root expanded
    sc::Document doc, expanded;
    std::vector<sc::Issue> issues;
    using Step = std::pair<std::size_t, std::size_t>;
    std::vector<Step> read, roots;
    JAGE_CHECK(doc.load(scene_dir(fx.project, "forest"), issues, [&](std::size_t done, std::size_t total) { read.emplace_back(done, total); }));
    JAGE_CHECK(read.size() == 9 && read.front() == Step(0, 8) && read.back() == Step(8, 8));
    std::vector<std::unique_ptr<sc::Document>> prefabs;
    const sc::PrefabLoader loader = [&](std::string_view path) -> const sc::Document* {
        auto d = std::make_unique<sc::Document>();
        std::vector<sc::Issue> ignored;
        if (!d->load(p::join(fx.project.folder(), path), ignored)) return nullptr;
        prefabs.push_back(std::move(d));
        return prefabs.back().get();
    };
    JAGE_CHECK(sc::expand_prefabs(doc, loader, expanded, issues, [&](std::size_t done, std::size_t total) { roots.emplace_back(done, total); }));
    JAGE_CHECK(roots.size() == 8 && roots.back() == Step(8, 8));
    // the flow: 0 before the frame of a deterministic flow, 0.9 prepared and held, 1 loaded, 1 for a failed or unknown handle
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    JAGE_CHECK(flow.boot(issues));
    flow.set_deterministic(true);
    const sc::SceneHandle forest = flow.load_async("forest", sc::LoadMode::Additive, false);
    JAGE_CHECK(flow.progress(forest) == 0.0f);
    flow.frame();
    JAGE_CHECK(flow.scene(forest)->state == sc::SceneState::Ready && flow.progress(forest) == sc::SceneManager::kPreparedProgress);
    JAGE_CHECK(flow.allow_activation(forest));
    flow.frame();
    JAGE_CHECK(flow.scene(forest)->state == sc::SceneState::Loaded && flow.progress(forest) == 1.0f);
    const sc::SceneHandle missing = flow.load_async("nope");
    JAGE_CHECK(flow.scene(missing)->state == sc::SceneState::Failed && flow.progress(missing) == 1.0f && flow.progress(sc::SceneHandle{999}) == 1.0f);
}

JAGE_TEST(flow_async, a_held_scene_uses_the_origin_at_activation_before_its_first_binding) {
    Fixture fx("flow-held-origin");
    fx.scene("held-grove", 1, 1);
    fx.save();
    static s::Vec3 bound{};
    sc::add_scene_file({"grove", ".placement", nullptr, [](const sc::Project&, const sc::Document& doc, bool, sc::SceneReads*) -> sc::SceneBinding {
        if (doc.name() != "held-grove") return {};
        return [](ecs::World& w, std::span<const ecs::Entity> rows) {
            if (!rows.empty()) bound = w.get_read<sc::Transform>(rows.front())->position;
        };
    }});
    ecs::World world;
    const ecs::Entity origin = world.create<sc::SceneOrigin>();
    world.get<sc::SceneOrigin>(origin)->space = sc::WorldSpace::Flat;
    world.get<sc::SceneOrigin>(origin)->ecef = {500, 0, 0};
    sc::SceneManager flow(world, fx.project);
    flow.set_deterministic(true);
    const sc::SceneHandle h = flow.load_async("held-grove", sc::LoadMode::Additive, false);
    flow.frame();
    JAGE_CHECK(flow.scene(h)->state == sc::SceneState::Ready && world.entity_count() == 1);
    world.get<sc::SceneOrigin>(origin)->ecef = {2001.5, 4, -30};
    JAGE_CHECK(flow.allow_activation(h));
    flow.frame();
    const sc::LoadedScene& scene = *flow.scene(h);
    JAGE_CHECK(scene.state == sc::SceneState::Loaded && scene.entities.size() == 4);
    if (scene.entities.size() != 4) return;
    std::printf("  held scene at binding: local (%.2f, %.2f, %.2f) m, world x %.2f m\n",
                static_cast<double>(bound.x), static_cast<double>(bound.y), static_cast<double>(bound.z), sc::to_world(world, bound).x);
    JAGE_CHECK(bound.x == -2001.5f && bound.y == -4 && bound.z == 30);
    JAGE_CHECK(world.get_read<sc::Transform>(scene.entities[1])->position.x == 0.5f);
    JAGE_CHECK(sc::world_matrix(world, scene.entities[3]).m[12] == 102.0f - 2001.5f);
    // The raw instantiation that makes a hidden template keeps its offsets.
    sc::Document tree;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(tree.load(scene_dir(fx.project, "tree"), issues));
    const auto model = sc::instantiate(tree, world);
    JAGE_CHECK(model.order.size() == 2 && world.get_read<sc::Transform>(model.order.front())->position.x == 0);
}

JAGE_TEST(flow_async, a_held_load_waits_prepared_and_comes_in_whole_at_its_activation) {
    Fixture fx("flow-hold");
    fx.scene("forest", 6, 2);
    fx.scene("harbor", 4, 0);
    fx.save();
    const bool own_pool = !jobs::started();
    if (own_pool) jobs::start(2);
    {
        ecs::World world;
        sc::SceneManager flow(world, fx.project);
        std::vector<sc::Issue> issues;
        JAGE_CHECK(flow.boot(issues));
        const sc::SceneHandle main_scene = flow.active();
        const std::size_t before = world.entity_count();
        const sc::SceneHandle forest = flow.load_async("forest", sc::LoadMode::Single, false);
        const sc::SceneHandle harbor = flow.load_async("harbor", sc::LoadMode::Additive);
        flow.wait_all();
        for (int frame = 0; frame < 3; ++frame) flow.frame();
        // prepared and held: nothing made, the main scene still active, the later load waits behind it
        JAGE_CHECK(flow.scene(forest)->state == sc::SceneState::Ready && flow.scene(harbor)->state == sc::SceneState::Loading);
        JAGE_CHECK(world.entity_count() == before && flow.active() == main_scene && flow.pending() == 2);
        JAGE_CHECK(flow.allow_activation(forest, false) && flow.allow_activation(forest));
        // one sync: the 16 entities of the forest, the main scene gone by the Single mode, then the harbor's 8
        JAGE_CHECK(flow.sync() == 2);
        JAGE_CHECK(flow.scene(forest)->state == sc::SceneState::Loaded && flow.scene(forest)->entities.size() == 16 && flow.scene(harbor)->entities.size() == 8);
        JAGE_CHECK(flow.active() == forest && flow.scene(main_scene) == nullptr && world.entity_count() == 24 && !flow.allow_activation(forest));
    }
    if (own_pool) jobs::stop();
}

JAGE_TEST(flow_async, each_load_waiting_for_activation_warns_once_and_enters_in_request_order) {
    Fixture fx("flow-held-warning");
    for (const char* name : {"hill", "lake", "gate", "path"}) fx.scene(name, 1, 0);
    fx.save();
    const bool own_pool = !jobs::started();
    if (own_pool) jobs::start(2);
    {
        ecs::World world;
        sc::SceneManager flow(world, fx.project);
        static std::atomic<std::int64_t> now{0};
        now = 0;
        const auto read_awake = +[]() noexcept { return now.load(); };
        p::backend::set_sleep_clocks(read_awake, read_awake);
        struct Counts { std::atomic<int> all{0}, lake{0}, gate{0}; } counts;
        jage::core::set_diagnostic_listener([](const jage::core::Diagnostic& d, void* user, void*) {
            if (d.severity != jage::core::Severity::Warning || d.subsystem != "scene" || !d.message.contains("AllowActivation")) return;
            auto& seen = *static_cast<Counts*>(user);
            ++seen.all;
            if (d.message.contains("hill") && d.message.contains("lake")) ++seen.lake;
            if (d.message.contains("hill") && d.message.contains("gate")) ++seen.gate;
        }, &counts, nullptr);
        const auto hill = flow.load_async("hill", sc::LoadMode::Additive, false);
        const auto lake = flow.load_async("lake");
        const auto path = flow.load_async("path");
        flow.wait_all();
        JAGE_CHECK(flow.unload(path) && flow.scene(hill)->state == sc::SceneState::Ready);
        now = 4'999'999'999;
        const auto gate = flow.load_async("gate");
        flow.wait_all();
        JAGE_CHECK(counts.all == 0);
        ++now;
        flow.frame();
        JAGE_CHECK(counts.all == 1 && counts.lake == 1 && flow.scene(lake)->state == sc::SceneState::Loading);
        now = 10'000'000'000;
        flow.frame();
        now = 20'000'000'000;
        flow.frame();
        JAGE_CHECK(counts.all == 2 && counts.lake == 1 && counts.gate == 1 && world.entity_count() == 0);
        JAGE_CHECK(flow.allow_activation(hill) && flow.sync() == 4);
        std::vector<sc::SceneHandle> loaded;
        for (const auto& event : events_of(flow)) if (event.kind == sc::SceneEventKind::Loaded) loaded.push_back(event.scene);
        const std::vector<sc::SceneHandle> order{hill, lake, gate};
        JAGE_CHECK(loaded == order && flow.pending() == 0 && counts.all == 2);
        jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
        p::backend::set_sleep_clocks(nullptr, nullptr);
    }
    if (own_pool) jobs::stop();
}

JAGE_TEST(flow_async, an_asynchronous_unload_leaves_play_at_once_and_destroys_over_frames_then_releases_unused_prefabs) {
    Fixture fx("flow-unload");
    fx.scene("forest", 6, 2);
    fx.scene("grove", 1, 1);
    fx.save();
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(flow.boot(issues));
    const sc::SceneHandle main_scene = flow.active();
    const std::size_t base = world.entity_count();
    const sc::SceneHandle forest = flow.load("forest", sc::LoadMode::Additive, issues), grove = flow.load("grove", sc::LoadMode::Additive, issues);
    JAGE_CHECK(flow.set_active(forest));
    const std::vector<ecs::Entity> made = flow.scene(forest)->entities;
    flow.set_unload_budget(5);
    JAGE_CHECK(flow.unload_async(forest));
    // out of play now: not found, no longer active, every entity of it disabled, none destroyed yet
    bool disabled = true;
    for (const ecs::Entity e : made) disabled = disabled && world.alive(e) && !world.enabled(e);
    JAGE_CHECK(disabled && !flow.find("forest").valid() && flow.active() == grove && flow.scene(forest)->state == sc::SceneState::Unloading && flow.progress(forest) == 0.0f);
    (void)events_of(flow);
    std::vector<float> seen;
    while (flow.scene(forest) != nullptr) {
        flow.frame();
        seen.push_back(flow.progress(forest));
    }
    // 16 entities at 5 a frame: four frames; the tree prefab stays cached, the grove still expands it
    JAGE_CHECK(seen.size() == 4 && seen[0] == 5.0f / 16.0f && seen[2] == 15.0f / 16.0f && seen[3] == 1.0f);
    JAGE_CHECK(world.entity_count() == base + 4 && flow.released_documents() == 0 && flow.scene_name(forest) == "forest");
    const std::vector<sc::SceneEvent> gone = events_of(flow);
    JAGE_CHECK(gone.size() == 1 && is(gone[0], sc::SceneEventKind::Unloaded, forest));
    // the last scene that expanded the tree goes: the release drops the cached prefab document
    JAGE_CHECK(flow.unload_async(grove));
    flow.frame();
    JAGE_CHECK(flow.scene(grove) == nullptr && flow.released_documents() == 1 && world.entity_count() == base && flow.active() == main_scene);
}

JAGE_TEST(flow_async, events_name_every_load_unload_and_change_of_the_active_scene_in_order) {
    Fixture fx("flow-events");
    fx.scene("forest", 2, 0);
    fx.scene("harbor", 1, 0);
    fx.save();
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(flow.boot(issues));
    const sc::SceneHandle main_scene = flow.active();
    std::vector<sc::SceneEvent> e = events_of(flow);
    JAGE_CHECK(e.size() == 2 && is(e[0], sc::SceneEventKind::ActiveChanged, main_scene, {}) && is(e[1], sc::SceneEventKind::Loaded, main_scene));
    const sc::SceneHandle forest = flow.load("forest", sc::LoadMode::Additive, issues);
    JAGE_CHECK(flow.set_active(forest) && flow.set_active(forest));
    e = events_of(flow);
    JAGE_CHECK(e.size() == 2 && is(e[0], sc::SceneEventKind::Loaded, forest) && e[0].mode == sc::LoadMode::Additive && is(e[1], sc::SceneEventKind::ActiveChanged, forest, main_scene));
    // a Single load: the new scene active first, then the others go, then its Loaded
    const sc::SceneHandle harbor = flow.load("harbor", sc::LoadMode::Single, issues);
    e = events_of(flow);
    JAGE_CHECK(e.size() == 4 && is(e[0], sc::SceneEventKind::ActiveChanged, harbor, forest) && is(e[1], sc::SceneEventKind::Unloaded, main_scene));
    JAGE_CHECK(is(e[2], sc::SceneEventKind::Unloaded, forest) && is(e[3], sc::SceneEventKind::Loaded, harbor) && e[3].mode == sc::LoadMode::Single);
    JAGE_CHECK(flow.scene_name(main_scene) == "main" && flow.scene_name(forest) == "forest");
    // the last scene unloaded: the role goes to none
    JAGE_CHECK(flow.unload(harbor));
    e = events_of(flow);
    JAGE_CHECK(e.size() == 2 && is(e[0], sc::SceneEventKind::ActiveChanged, {}, harbor) && is(e[1], sc::SceneEventKind::Unloaded, harbor) && events_of(flow).empty());
}

JAGE_TEST(flow_async, a_deterministic_flow_brings_a_load_in_at_the_next_frame_while_the_workers_are_busy) {
    Fixture fx("flow-frame");
    fx.scene("forest", 40, 3);
    fx.save();
    const bool own_pool = !jobs::started();
    if (own_pool) jobs::start(2);
    {
        // every worker busy for a while: the frame waits for the load, the frames between never see it
        std::vector<std::unique_ptr<jobs::Counter>> busy;
        for (unsigned i = 0; i < jobs::worker_count() + 1; ++i) {
            busy.push_back(std::make_unique<jobs::Counter>());
            jobs::run(jobs::JobDesc{"busy", "test", [] { std::this_thread::sleep_for(std::chrono::milliseconds(150)); }, busy.back().get()});
        }
        ecs::World world;
        sc::SceneManager flow(world, fx.project);
        std::vector<sc::Issue> issues;
        JAGE_CHECK(flow.boot(issues));
        flow.set_deterministic(true);
        const std::size_t before = world.entity_count();
        const sc::SceneHandle forest = flow.load_async("forest");
        for (int i = 0; i < 3; ++i) flow.poll();
        JAGE_CHECK(flow.scene(forest)->state == sc::SceneState::Loading && flow.progress(forest) == 0.0f && world.entity_count() == before);
        flow.frame();
        JAGE_CHECK(flow.scene(forest)->state == sc::SceneState::Loaded && world.entity_count() == before + 86);
        for (const auto& c : busy) jobs::wait(*c);
    }
    if (own_pool) jobs::stop();
}

JAGE_TEST(flow_async, an_entity_kept_across_loads_survives_a_single_load_and_the_unload_of_its_scene_with_its_children) {
    Fixture fx("flow-keep");
    fx.scene("forest", 3, 0);
    fx.scene("harbor", 1, 0);
    fx.save();
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(flow.boot(issues));
    const sc::SceneHandle forest = flow.load("forest", sc::LoadMode::Additive, issues);
    const ecs::Entity object = flow.scene(forest)->entities[0];
    const auto refs = ecs::children_of(world, object);
    JAGE_CHECK(refs.size() == 1);
    const ecs::Entity part = ecs::Entity::from_id(refs[0].id);
    JAGE_CHECK(flow.keep_across_loads(object) && flow.owner_of(object) == flow.persistent() && flow.owner_of(part) == flow.persistent());
    // the scene it came from unloads asynchronously, then a Single load replaces every other scene
    JAGE_CHECK(flow.unload_async(forest));
    for (int i = 0; i < 2; ++i) flow.frame();
    (void)flow.load("harbor", sc::LoadMode::Single, issues);
    JAGE_CHECK(flow.scene(forest) == nullptr && !flow.find("main").valid() && world.alive(object) && world.alive(part));
    JAGE_CHECK(ecs::parent_of(world, part) == object && world.enabled(object) && world.enabled(part));
    const sc::Transform* t = world.get_read<sc::Transform>(part);
    JAGE_CHECK(t != nullptr && t->position.x == 0.5f);
}

JAGE_TEST(flow_async, polling_a_held_load_while_it_prepares_reads_only_what_its_job_finished) {
    // sync and progress while the workers prepare: ThreadSanitizer names any read of the job's state before its counter
    Fixture fx("flow-poll");
    fx.scene("forest", 400, 4);
    fx.scene("harbor", 400, 0);
    fx.save();
    const bool own_pool = !jobs::started();
    if (own_pool) jobs::start(2);
    {
        ecs::World world;
        sc::SceneManager flow(world, fx.project);
        std::vector<sc::Issue> issues;
        JAGE_CHECK(flow.boot(issues));
        const sc::SceneHandle forest = flow.load_async("forest", sc::LoadMode::Additive, false), harbor = flow.load_async("harbor", sc::LoadMode::Additive, false);
        float last = 0;
        bool rising = true;
        for (int i = 0; i < 200000 && flow.scene(harbor)->state != sc::SceneState::Ready; ++i) {
            (void)flow.sync();
            const float now = flow.progress(forest);
            rising = rising && now >= last;
            last = now;
        }
        flow.wait_all();
        (void)flow.sync();
        JAGE_CHECK(rising && flow.scene(forest)->state == sc::SceneState::Ready && flow.scene(harbor)->state == sc::SceneState::Ready && flow.progress(forest) == sc::SceneManager::kPreparedProgress);
    }
    if (own_pool) jobs::stop();
}

JAGE_TEST(flow_async, in_a_deterministic_flow_only_the_frame_holds_a_prepared_load) {
    Fixture fx("flow-hold-frame");
    fx.scene("forest", 2, 0);
    fx.save();
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(flow.boot(issues));
    flow.set_deterministic(true);
    // without a pool the preparation is done at the request: the hold still shows only at the next frame
    const sc::SceneHandle forest = flow.load_async("forest");
    JAGE_CHECK(flow.allow_activation(forest, false));
    flow.poll();
    JAGE_CHECK(flow.scene(forest)->state == sc::SceneState::Loading && flow.progress(forest) == 0.0f);
    flow.frame();
    JAGE_CHECK(flow.scene(forest)->state == sc::SceneState::Ready && flow.progress(forest) == sc::SceneManager::kPreparedProgress);
}

namespace {
std::shared_ptr<std::atomic_bool> g_file_read;  // a file of the scenes that load now, null: they have none
sc::SceneBinding read_file(const sc::Project&, const sc::Document&, bool, sc::SceneReads* reads) {
    if (g_file_read != nullptr && reads != nullptr) reads->push_back(g_file_read);
    return {};
}
}  // namespace

// Bug: a fixed clock's frame waited for the files of a scene that loads, and no count of the frame's waits showed it.
JAGE_TEST(flow_async, a_deterministic_frame_that_waits_for_a_scenes_file_counts_the_wait) {
    sc::add_scene_file(sc::SceneFile{"flow-test", ".flowtest", nullptr, &read_file});
    Fixture fx("flow-file-wait");
    fx.scene("forest", 2, 0);
    fx.save();
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(flow.boot(issues));
    flow.set_deterministic(true);
    g_file_read = std::make_shared<std::atomic_bool>(false);
    const sc::SceneHandle forest = flow.load_async("forest");
    const jage::core::FrameThread frames("test");
    jage::core::reset_frame_load_waits();
    std::thread reader([flag = g_file_read] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        flag->store(true, std::memory_order_release);
        flag->notify_all();
    });
    flow.frame();
    reader.join();
    g_file_read = nullptr;
    const jage::core::FrameLoadWaits waits = jage::core::frame_load_waits();
    JAGE_CHECK(flow.scene(forest)->state == sc::SceneState::Loaded && waits.count == 1 && waits.longest_ns > 10'000'000 && waits.longest.find("forest") != std::string::npos);
}

JAGE_TEST(flow_async, an_entity_kept_while_its_scene_unloads_is_enabled_again_and_leaves_the_unloads_count) {
    Fixture fx("flow-keep-unloading");
    fx.scene("forest", 3, 0);
    fx.save();
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(flow.boot(issues));
    const sc::SceneHandle forest = flow.load("forest", sc::LoadMode::Additive, issues);
    const ecs::Entity object = flow.scene(forest)->entities[0];
    const ecs::Entity part = ecs::Entity::from_id(ecs::children_of(world, object)[0].id);
    flow.set_unload_budget(2);
    JAGE_CHECK(flow.unload_async(forest) && !world.enabled(object));
    JAGE_CHECK(flow.keep_across_loads(object) && world.enabled(object) && world.enabled(part));
    // four of the six entities still go, two a frame
    flow.frame();
    JAGE_CHECK(flow.progress(forest) == 0.5f);
    flow.frame();
    JAGE_CHECK(flow.scene(forest) == nullptr && world.alive(object) && world.alive(part) && world.entity_count() == 2);
}

JAGE_TEST(flow_async, unloading_a_load_that_is_not_in_ends_it_as_failed) {
    Fixture fx("flow-cancel");
    fx.scene("forest", 2, 0);
    fx.save();
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(flow.boot(issues));
    const sc::SceneHandle held = flow.load_async("forest", sc::LoadMode::Additive, false), queued = flow.load_async("forest");
    flow.frame();
    JAGE_CHECK(flow.scene(held)->state == sc::SceneState::Ready && flow.unload(held) && flow.unload_async(queued));
    for (const sc::SceneHandle h : {held, queued}) {
        const sc::LoadedScene* s = flow.scene(h);
        JAGE_CHECK(s != nullptr && s->state == sc::SceneState::Failed && !s->issues.empty() && s->issues.back().text().find("unloaded before it came in") != std::string::npos);
    }
    // the cancelled preparations make nothing, and a second unload drops the record
    flow.frame();
    JAGE_CHECK(flow.pending() == 0 && world.entity_count() == 0 && flow.progress(held) == 1.0f && flow.unload(held) && flow.scene(held) == nullptr);
}

JAGE_TEST(flow_async, the_names_of_unloaded_scenes_stay_for_the_last_256) {
    Fixture fx("flow-names");
    fx.scene("harbor", 1, 0);
    fx.save();
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(flow.boot(issues));
    std::vector<sc::SceneHandle> gone;
    for (int i = 0; i < 300; ++i) {
        gone.push_back(flow.load("harbor", sc::LoadMode::Additive, issues));
        JAGE_CHECK(flow.unload(gone.back()));
    }
    JAGE_CHECK(flow.scene_name(gone[0]).empty() && flow.scene_name(gone[43]).empty() && flow.scene_name(gone[44]) == "harbor" && flow.scene_name(gone.back()) == "harbor");
}
