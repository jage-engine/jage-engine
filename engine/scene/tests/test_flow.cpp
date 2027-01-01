#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"
#include "testing.hpp"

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

struct Fixture {
    jage::test::TempDir root_dir;
    std::string root;
    sc::Project project;
    explicit Fixture(const char* tag) : root_dir(tag, false), root(root_dir.child("project")) {}
    // A scene of `roots` objects (each with a child when `child`) and `instances` instances of the tree prefab.
    void scene(const char* name, int roots, bool child, int instances, bool persistent = false) {
        (void)project.add_document(name, "scene", false, persistent);
        sc::Document d;
        d.set_name(name);
        for (int i = 0; i < roots; ++i) {
            sc::Entity& e = d.create("object-" + std::to_string(i), {});
            e.components["Transform"] = transform_at(static_cast<float>(i));
            const sc::LocalId id = e.id;
            if (child) d.create("part-" + std::to_string(i), id).components["Transform"] = transform_at(static_cast<float>(i) + 0.5f);
        }
        for (int i = 0; i < instances; ++i) {
            sc::Entity& e = d.create("tree-" + std::to_string(i), {});
            e.components["Transform"] = transform_at(static_cast<float>(100 + i));
            e.prefab = std::make_unique<sc::PrefabInstance>();
            e.prefab->path = "prefabs/tree";
        }
        std::vector<sc::Issue> issues;
        JAGE_CHECK(d.save(scene_dir(project, name), issues));
    }
};

Fixture make_fixture(const char* tag) {
    Fixture fx(tag);
    std::string error;
    JAGE_CHECK(sc::Project::create(fx.root, "flow", error) && fx.project.open(fx.root, error));
    (void)fx.project.add_document("tree", "prefab");
    sc::Document tree;
    tree.set_name("tree");
    tree.set_prefab(true);
    sc::Entity& trunk = tree.create("Trunk", {});
    trunk.components["Transform"] = transform_at(0.0f);
    const sc::LocalId trunk_id = trunk.id;
    tree.create("Crown", trunk_id).components["Transform"] = transform_at(2.0f);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(tree.save(scene_dir(fx.project, "tree"), issues));
    return fx;
}

// The component values of the entities, as text, in order: equal digests mean equal content.
std::uint64_t digest(ecs::World& world, const std::vector<ecs::Entity>& entities) {
    std::uint64_t h = 0;
    for (const ecs::Entity e : entities) {
        for (const s::Type* t : s::types()) {
            if (!t->is_component || !world.has(e, t->hash)) continue;
            h = jage::core::hash_combine(h, jage::core::fnv1a64(t->name));
            h = jage::core::hash_combine(h, jage::core::fnv1a64(j::write(s::to_json(*t, world.get_read(e, t->hash)))));
        }
    }
    return h;
}

}  // namespace

// A climbing prefab path: the flow keeps the placeholder, names the refusal and reads nothing outside.
JAGE_TEST(flow, a_prefab_path_that_climbs_out_of_the_project_is_refused) {
    Fixture fx = make_fixture("flow-climb");
    const std::string outside_name = std::string(p::file_name(fx.root)) + "-outside";
    const std::string outside = p::join(p::parent_path(fx.root), outside_name);
    sc::Document tree;
    tree.set_name("tree");
    tree.set_prefab(true);
    sc::Entity& trunk = tree.create("Trunk", {});
    trunk.components["Transform"] = transform_at(0.0f);
    const sc::LocalId trunk_id = trunk.id;
    tree.create("Outer", trunk_id).components["Transform"] = transform_at(1.0f);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(tree.save(p::join(outside, "tree"), issues));
    (void)fx.project.add_document("climb", "scene");
    sc::Document d;
    d.set_name("climb");
    sc::Entity& e = d.create("tree-0", {});
    e.components["Transform"] = transform_at(5.0f);
    e.prefab = std::make_unique<sc::PrefabInstance>();
    e.prefab->path = "../" + outside_name + "/tree";
    JAGE_CHECK(d.save(p::join(fx.root, "scenes/climb"), issues));
    std::string error;
    JAGE_CHECK(fx.project.save(error));
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    const sc::SceneHandle h = flow.load("climb", sc::LoadMode::Additive, issues);
    const sc::LoadedScene* rec = flow.scene(h);
    JAGE_CHECK(rec != nullptr && rec->state == sc::SceneState::Loaded);
    bool outer = false, refused = false;
    if (rec != nullptr) {
        for (const auto& [id, name] : rec->names) outer = outer || name == "Outer";
        for (const sc::Issue& i : rec->issues) refused = refused || i.text().find("climbs out") != std::string::npos;
        for (const sc::Issue& i : issues) refused = refused || i.text().find("climbs out") != std::string::npos;
    }
    JAGE_CHECK(!outer && refused);
    (void)p::remove_directory(outside);
}

// Bug: expanding a scene's prefabs dropped its space, so a flat or geodetic scene with a prefab ran as a local one
JAGE_TEST(flow, a_scene_places_its_objects_as_its_space_says_with_and_without_a_prefab) {
    Fixture fx = make_fixture("flow-space");
    struct Case { const char* name; std::optional<sc::WorldSpace> says; };
    const Case cases[] = {{"unsaid", {}}, {"local", sc::WorldSpace::Local}, {"flat", sc::WorldSpace::Flat}, {"geodetic", sc::WorldSpace::Geodetic}};
    const jage::schema::Vec3d stands{4027893.5, 307045.25, 4919475.75};
    const auto file_of = [](const Case& c, bool trees) { return std::string(c.name) + (trees ? "-trees" : "-bare"); };
    std::string error;
    std::vector<sc::Issue> issues;
    for (const Case& c : cases) for (const bool trees : {false, true}) {
        const std::string name = file_of(c, trees);
        (void)fx.project.add_document(name, "scene");
        sc::Document d;
        d.set_name(name);
        if (c.says) d.set_space(*c.says);
        sc::Entity& ship = d.create("Ship", {});
        ship.components["Transform"] = transform_at(5.0f);
        ship.components["WorldPosition"] = j::Value(j::Object{{"ecef", j::Value(j::Array{j::Value(stands.x), j::Value(stands.y), j::Value(stands.z)})}});
        if (trees) {
            sc::Entity& tree = d.create("Tree", {});
            tree.prefab = std::make_unique<sc::PrefabInstance>();
            tree.prefab->path = "prefabs/tree";
        }
        JAGE_CHECK(d.save(scene_dir(fx.project, name), issues));
    }
    JAGE_CHECK(fx.project.save(error));
    for (const Case& c : cases) for (const bool trees : {false, true}) {
        const sc::WorldSpace space = c.says.value_or(sc::WorldSpace::Local);
        ecs::World world;
        sc::SceneManager flow(world, fx.project);
        const sc::LoadedScene* const rec = flow.scene(flow.load(file_of(c, trees), sc::LoadMode::Additive, issues));
        ecs::Entity ship = ecs::kNullEntity;
        if (rec != nullptr) for (const ecs::Entity e : rec->entities) if (world.has<sc::WorldPosition>(e)) ship = e;
        JAGE_CHECK(ship.valid());
        if (!ship.valid()) continue;
        sc::sync_world_transforms(world);
        const jage::schema::Vec3 at = world.get_read<sc::Transform>(ship)->position;
        const jage::schema::Vec3 wanted = space == sc::WorldSpace::Flat ? jage::schema::Vec3{4027893.5f, 307045.25f, 4919475.75f} : jage::schema::Vec3{5, 0, 0};
        // on the earth without an origin a Transform names no place, so the WorldPosition stays
        const bool placed = sc::place_root_local(world, ship, {1, 2, 3}, {});
        const jage::schema::Vec3d after = world.get_read<sc::WorldPosition>(ship)->ecef;
        const bool stays = after.x == stands.x && after.y == stands.y && after.z == stands.z;
        std::printf("    %s runs as %s: the ship at (%.2f, %.2f, %.2f), its place %s\n", file_of(c, trees).c_str(), std::string(sc::world_space_name(sc::world_space(world))).c_str(),
                    static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z), stays ? "stays" : "goes along");
        JAGE_CHECK(sc::world_space(world) == space && at.x == wanted.x && at.y == wanted.y && at.z == wanted.z);
        JAGE_CHECK(placed == (space != sc::WorldSpace::Geodetic) && stays == (space == sc::WorldSpace::Geodetic));
    }
}

// Bug: a scene that names no space ran in another one than its WorldOrigin says: always geodetic, and local with a prefab in it
JAGE_TEST(flow, a_scene_runs_in_the_space_of_its_world_origin_with_and_without_a_prefab) {
    Fixture fx = make_fixture("flow-origin-space");
    std::string error;
    std::vector<sc::Issue> issues;
    const auto name_of = [](bool flat, bool trees) { return std::string(flat ? "flat" : "geodetic") + (trees ? "-trees" : "-bare"); };
    for (const bool flat : {false, true}) for (const bool trees : {false, true}) {
        (void)fx.project.add_document(name_of(flat, trees), "scene");
        sc::Document d;
        d.set_name(name_of(flat, trees));
        d.create("Quay", {}).components["WorldOrigin"] = j::Value(j::Object{{"$v", j::Value(std::int64_t{2})}, {"space", j::Value(flat ? "Flat" : "Geodetic")}});
        if (trees) {
            sc::Entity& tree = d.create("Tree", {});
            tree.prefab = std::make_unique<sc::PrefabInstance>();
            tree.prefab->path = "prefabs/tree";
        }
        JAGE_CHECK(d.save(scene_dir(fx.project, name_of(flat, trees)), issues));
    }
    JAGE_CHECK(fx.project.save(error));
    for (const bool flat : {false, true}) for (const bool trees : {false, true}) {
        ecs::World world;
        sc::SceneManager flow(world, fx.project);
        JAGE_CHECK(flow.load(name_of(flat, trees), sc::LoadMode::Additive, issues).valid());
        std::printf("    %s runs as %s before an origin is attached\n", name_of(flat, trees).c_str(), std::string(sc::world_space_name(sc::world_space(world))).c_str());
        JAGE_CHECK(sc::find_scene_origin(world) == nullptr && sc::world_space(world) == (flat ? sc::WorldSpace::Flat : sc::WorldSpace::Geodetic));
    }
}

JAGE_TEST(flow, additive_load_then_unload_leaves_the_world_as_before) {
    Fixture fx = make_fixture("flow1");
    fx.scene("hud", 3, false, 0, true);
    fx.scene("forest", 6, true, 2);
    fx.scene("harbor", 4, false, 0);
    std::string error;
    JAGE_CHECK(fx.project.save(error));
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(flow.boot(issues) && issues.empty());
    const sc::SceneHandle main_scene = flow.find("main");
    JAGE_CHECK(main_scene.valid() && flow.active() == main_scene && flow.scene(flow.persistent())->entities.size() == 3 && world.entity_count() == 3);
    // runtime entities handed to a scene belong to it like the loaded ones
    const ecs::Entity runtime = world.create<sc::Transform>(), visitor = world.create<sc::Transform>();
    JAGE_CHECK(flow.adopt(runtime, main_scene) && flow.adopt(visitor, main_scene));
    std::vector<ecs::Entity> base = flow.scene(flow.persistent())->entities;
    base.push_back(runtime);
    const std::size_t base_count = world.entity_count();
    const std::uint64_t base_digest = digest(world, base);

    const sc::SceneHandle forest = flow.load("forest", sc::LoadMode::Additive, issues);
    JAGE_CHECK(forest.valid() && issues.empty() && flow.active() == main_scene);
    const sc::LoadedScene* loaded = flow.scene(forest);
    JAGE_CHECK(loaded->state == sc::SceneState::Loaded && loaded->entities.size() == 16 && world.entity_count() == base_count + 16);
    bool owned = true;
    for (const ecs::Entity e : loaded->entities) owned = owned && flow.owner_of(e) == forest;
    JAGE_CHECK(owned);
    const ecs::Entity spawned = world.create<sc::Transform>();
    JAGE_CHECK(flow.adopt(spawned, forest) && ecs::set_parent(world, visitor, loaded->entities.front()));

    JAGE_CHECK(flow.unload(forest));
    JAGE_CHECK(world.entity_count() == base_count && digest(world, base) == base_digest);
    JAGE_CHECK(flow.scene(forest) == nullptr && !flow.find("forest").valid() && !world.alive(spawned));
    JAGE_CHECK(world.alive(visitor) && !world.has<ecs::Parent>(visitor) && flow.owner_of(visitor) == main_scene);
    ecs::QueryDesc desc;
    desc.all = {ecs::type_id<sc::SceneOwner>()};
    ecs::Query owners(world, desc);
    std::size_t stale = 0;
    owners.each_chunk([&](ecs::ChunkView& v) { for (const sc::SceneOwner& o : v.get_read<sc::SceneOwner>()) if (o.scene == forest.id) ++stale; });
    JAGE_CHECK(stale == 0 && !flow.unload(flow.persistent()) && !flow.unload(forest));

    // a missing document is a named issue and no scene
    issues.clear();
    JAGE_CHECK(!flow.load("nope", sc::LoadMode::Additive, issues).valid() && issues.size() == 1 && flow.scenes().size() == 2);

    // a single load swaps every non-persistent scene and keeps the persistent scope
    JAGE_CHECK(flow.load("forest", sc::LoadMode::Additive, issues).valid());
    const sc::SceneHandle harbor = flow.load("harbor", sc::LoadMode::Single, issues);
    JAGE_CHECK(harbor.valid() && flow.active() == harbor && !flow.find("main").valid() && !flow.find("forest").valid());
    JAGE_CHECK(world.entity_count() == 3 + 4 && flow.scene(flow.persistent())->entities.size() == 3 && !world.alive(runtime));
    JAGE_CHECK(flow.unload(harbor) && !flow.active().valid() && world.entity_count() == 3);
    (void)p::remove_directory(fx.root);
}

JAGE_TEST(flow, an_unload_slice_unlinks_siblings_from_a_surviving_parent_once) {
    ecs::World world;
    const ecs::Entity root = world.create(), visitor = world.create();
    std::vector<ecs::Entity> ledger;
    constexpr unsigned count = 1024;
    for (unsigned i = 0; i < count; ++i) {
        const ecs::Entity child = world.create<sc::SceneOwner>();
        world.get<sc::SceneOwner>(child)->scene = 2;
        JAGE_CHECK(ecs::set_parent(world, child, root));
        ledger.push_back(child);
    }
    JAGE_CHECK(ecs::set_parent(world, visitor, ledger.back()));
    JAGE_CHECK(sc::destroy_owned(world, 2, ledger, count - 1) == count - 1);
    JAGE_CHECK(world.destroy_links_examined() == count && ledger.size() == 1);
    const auto remaining = ecs::children_of(world, root);
    JAGE_CHECK(remaining.size() == 1 && remaining.front().id == ledger.front().id());
    JAGE_CHECK(world.alive(visitor) && !world.has<ecs::Parent>(visitor));
    JAGE_CHECK(sc::destroy_owned(world, 2, ledger, 1) == 1 && !world.has<ecs::Children>(root));
}

JAGE_TEST(flow, async_load_equals_sync_load) {
    Fixture fx = make_fixture("flow2");
    fx.scene("hud", 3, false, 0, true);
    std::vector<std::string> areas;
    for (int i = 0; i < 8; ++i) { areas.push_back("area-" + std::to_string(i)); fx.scene(areas.back().c_str(), 40 + i, true, 3); }
    std::string error;
    JAGE_CHECK(fx.project.save(error));
    for (const char* old : {"area-2", "area-5"}) {  // scene files of format version 0 load on several workers at once
        const std::string file = p::join(scene_dir(fx.project, old), "scene.json");
        std::string text;
        const std::string written = "\"version\": " + std::to_string(jage::scene::kSceneFormatVersion);
        JAGE_CHECK(p::read_text(file, text) && text.find(written) != std::string::npos);
        if (text.find(written) != std::string::npos) text.replace(text.find(written), written.size(), "\"version\": 0");
        JAGE_CHECK(p::write_text(file, text));
    }
    const bool own_pool = !jobs::started();
    if (own_pool) jobs::start(4);
    {
        ecs::World sync_world, async_world, stepped_world;
        sc::SceneManager sync_flow(sync_world, fx.project), async_flow(async_world, fx.project), stepped_flow(stepped_world, fx.project);
        std::vector<sc::Issue> issues;
        JAGE_CHECK(sync_flow.boot(issues) && async_flow.boot(issues) && stepped_flow.boot(issues));
        for (const std::string& a : areas) {
            JAGE_CHECK(sync_flow.load(a, sc::LoadMode::Additive, issues).valid());
            JAGE_CHECK(async_flow.load_async(a).valid() && stepped_flow.load_async(a).valid());
        }
        async_flow.wait_all();
        while (stepped_flow.pending() > 0) { (void)stepped_flow.sync(1); (void)jobs::help_once(); }
        std::size_t expected = 3;
        for (int i = 0; i < 8; ++i) expected += static_cast<std::size_t>((40 + i) * 2 + 3 * 2);
        JAGE_CHECK(issues.empty() && sync_world.entity_count() == expected && async_world.entity_count() == expected && stepped_world.entity_count() == expected);
        JAGE_CHECK(ecs::world_hash(sync_world) == ecs::world_hash(async_world) && ecs::world_hash(sync_world) == ecs::world_hash(stepped_world));
        JAGE_CHECK(async_flow.find("area-3").valid() && async_flow.scene(async_flow.find("area-3"))->entities.size() == (43 * 2 + 6));
        for (const sc::SceneManager* flow : {&sync_flow, &async_flow}) {  // either way in names what each stage took
            const sc::SceneLoadTimes& t = flow->scene(flow->find("area-3"))->times;
            JAGE_CHECK(t.entities == 43 * 2 + 6 && t.text.files == 43 + 3 + 1 && t.text.bytes > 0 && t.text.read_ns > 0 && t.text.parse_ns > 0 && t.text.build_ns > 0);
            JAGE_CHECK(t.expand_ns > 0 && t.prepare_ns > 0 && t.bind_ns == 0 && t.create_ns > 0 && t.close_ns > 0);
        }
    }
    if (own_pool) jobs::stop();
    (void)p::remove_directory(fx.root);
}

struct SceneChurnProbe { float rate = 1.0f; };
JAGE_COMPONENT(SceneChurnProbe, 1) { b.internal(); JAGE_FIELD(rate).range(0, 1); }

namespace {
std::atomic<int> g_churn_refusals{0};
void count_churn_refusal(const jage::core::Diagnostic& d, void*, void*) {
    if (d.subsystem == "schema" && d.message.starts_with("the change of SceneChurnProbe was refused: ")) g_churn_refusals.fetch_add(1);
}
}  // namespace

// An asynchronous load prepares on a job while the owner changes its component types: each read sits in a scope (macos-tsan),
// every load completes, a change refused while a reader holds the gate keeps the old definition and the next one applies.
JAGE_TEST(flow, an_async_load_prepares_while_the_owner_changes_its_component_types) {
    Fixture fx = make_fixture("flow-churn");
    (void)fx.project.add_document("churn", "scene", false, false);
    sc::Document d;
    d.set_name("churn");
    for (int i = 0; i < 64; ++i) {
        sc::Entity& e = d.create("probe-" + std::to_string(i), {});
        e.components["Transform"] = transform_at(static_cast<float>(i));
        SceneChurnProbe probe;
        probe.rate = 0.5f;
        e.components["SceneChurnProbe"] = s::to_json(*s::find_type("SceneChurnProbe"), &probe, sc::scene_ref_codec());
    }
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.save(scene_dir(fx.project, "churn"), issues));
    std::string error;
    JAGE_CHECK(fx.project.save(error));
    const bool own_pool = !jobs::started();
    if (own_pool) jobs::start(2);
    s::set_owner_thread();
    g_churn_refusals.store(0);
    jage::core::set_diagnostic_listener(&count_churn_refusal, nullptr, nullptr);
    int tried = 0, applied = 0, forced = 0, settled = 0;
    double current = s::find_type("SceneChurnProbe")->fields[0].max;
    bool kept = true;
    const auto change = [&] {
        s::Type t = s::declare<SceneChurnProbe>("SceneChurnProbe", 1, true, false, [](s::Builder<SceneChurnProbe>& b) {
            b.internal();
            JAGE_FIELD(rate).range(0, 1);
        }, {});
        t.fields[0].max = 1.0 + ++tried;
        const bool ok = s::register_type(std::move(t));
        if (ok) { ++applied; current = 1.0 + tried; }
        kept = kept && s::find_type("SceneChurnProbe")->fields[0].max == current;
        return ok;
    };
    {
        ecs::World world;
        sc::SceneManager flow(world, fx.project);
        JAGE_CHECK(flow.boot(issues));
        for (int round = 0; round < 12; ++round) {
            JAGE_CHECK(flow.load_async("churn").valid());
            if (round % 4 == 0) {
                // a change refused while the load prepares, as a reader held past the bound refuses it
                s::refuse_drains_for_tests(0, 1);
                if (!change()) ++forced;
            }
            while (flow.pending() > 0) {
                (void)change();
                (void)flow.sync(1);
                (void)jobs::help_once();
            }
            // no load prepares now, so no reader holds the gate: this change applies
            if (change()) ++settled;
        }
        flow.wait_all();
        jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
        const int refusals = g_churn_refusals.load();
        std::printf("    12 asynchronous loads of 64 probes each across %d changes: %d applied, %d refused (%d forced), %zu entities, %zu issues\n", tried, applied, refusals, forced, world.entity_count(), issues.size());
        JAGE_CHECK(issues.empty() && world.entity_count() >= 12u * 64u);
        JAGE_CHECK(forced == 3 && settled == 12 && applied > settled && kept);
        JAGE_CHECK(refusals == tried - applied && s::find_type("SceneChurnProbe")->fields[0].max == 1.0 + tried);
    }
    s::refuse_drains_for_tests(0, 0);
    if (own_pool) jobs::stop();
    (void)p::remove_directory(fx.root);
}

// The flow's hook before a load makes its entities: once per document, at the boot and for a synchronous and an asynchronous
// load, with the document's prefabs expanded and none of its entities made yet (the script services bind collider meshes there).
JAGE_TEST(flow, before_instantiate_sees_every_expanded_document_before_its_entities) {
    Fixture fx = make_fixture("flow3");
    fx.scene("hud", 3, false, 0, true);
    fx.scene("forest", 6, true, 2);
    fx.scene("harbor", 4, false, 0);
    std::string error;
    JAGE_CHECK(fx.project.save(error));
    const bool own_pool = !jobs::started();
    if (own_pool) jobs::start(2);
    {
        ecs::World world;
        sc::SceneManager flow(world, fx.project);
        std::vector<std::string> seen;  // the document's name and entities, the world's entities at the call
        flow.set_before_instantiate([&](const sc::Document& d) { seen.push_back(std::string(d.name()) + " " + std::to_string(d.all().size()) + " " + std::to_string(world.entity_count())); });
        std::vector<sc::Issue> issues;
        JAGE_CHECK(flow.boot(issues));
        const std::size_t booted = world.entity_count();
        JAGE_CHECK(flow.load("forest", sc::LoadMode::Additive, issues).valid());
        const std::size_t with_forest = world.entity_count();
        JAGE_CHECK(flow.load_async("harbor").valid());
        flow.wait_all();
        for (const std::string& s : seen) std::printf("    %s\n", s.c_str());
        JAGE_CHECK(seen.size() == 4 && seen[0] == "hud 3 0" && seen[1].starts_with("main ") && seen[1].ends_with(" 3"));
        JAGE_CHECK(seen[2] == "forest 16 " + std::to_string(booted) && seen[3] == "harbor 4 " + std::to_string(with_forest) && world.entity_count() == with_forest + 4);
    }
    if (own_pool) jobs::stop();
    (void)p::remove_directory(fx.root);
}

// a component naming assets, as a MeshRenderer or a Collider does
struct HeldTag { static constexpr std::string_view name = "mesh"; };
struct AssetHolder {
    s::AssetRef<HeldTag> asset{};
    s::Buffer<s::AssetRef<HeldTag>, 2> more;
};
JAGE_COMPONENT(AssetHolder, 1) { JAGE_FIELD(asset); JAGE_FIELD(more); }
struct OtherHolder {
    s::AssetRef<HeldTag> asset{};
};
JAGE_COMPONENT(OtherHolder, 1) { JAGE_FIELD(asset); }

namespace {
std::string hex(std::uint64_t id) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(id));
    return b;
}
// a scene of `count` entities whose AssetHolder names `asset` and, in its buffer, `more`
void holder_scene(Fixture& fx, const char* name, int count, std::uint64_t asset, std::uint64_t more) {
    (void)fx.project.add_document(name, "scene");
    sc::Document d;
    d.set_name(name);
    for (int i = 0; i < count; ++i) {
        sc::Entity& e = d.create("holder-" + std::to_string(i), {});
        e.components["Transform"] = transform_at(static_cast<float>(i));
        j::Array list;
        list.emplace_back(hex(more));
        j::Object o;
        o.emplace_back("asset", j::Value(hex(asset)));
        o.emplace_back("more", j::Value(std::move(list)));
        e.components["AssetHolder"] = j::Value(std::move(o));
    }
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.save(scene_dir(fx.project, name), issues));
}
}  // namespace

// A loaded scene's document is a user of every asset it names and of its scene id while it is loaded, entities or not.
JAGE_TEST(flow, a_loaded_scenes_document_counts_its_assets_and_its_scene_id_until_it_unloads) {
    constexpr std::uint64_t kAsset = 0x5e1ea5e0000006a1ull, kMore = 0x5e1ea5e0000006a2ull, kOther = 0x5e1ea5e0000006a3ull;
    Fixture fx = make_fixture("flow-doc-users");
    holder_scene(fx, "held", 2, kAsset, kMore);
    std::string error;
    JAGE_CHECK(fx.project.save(error));
    ecs::World world;
    sc::SceneManager flow(world, std::move(fx.project));
    const sc::SceneHandle h = flow.load_async("held", sc::LoadMode::Additive, false);
    flow.wait(h);
    const std::vector<std::uint64_t> expected{kAsset, kMore};
    JAGE_CHECK(flow.scene(h)->state == sc::SceneState::Ready && std::ranges::equal(flow.load_assets(h), expected));
    JAGE_CHECK(flow.allow_activation(h) && flow.sync() == 1 && std::ranges::equal(flow.load_assets(h), expected));
    const std::vector<std::uint64_t> candidates{kAsset, kMore, kOther, sc::scene_asset_id("held")};
    sc::AssetUsers loaded(candidates);
    flow.count_asset_users(loaded);
    JAGE_CHECK(loaded.users(kAsset) == 3 && loaded.users(kMore) == 3 && loaded.users(kOther) == 0 && loaded.users(sc::scene_asset_id("held")) == 1);
    JAGE_CHECK(loaded.rows == 2);
    for (const ecs::Entity e : std::vector<ecs::Entity>(flow.scene(h)->entities)) world.destroy(e);
    sc::AssetUsers emptied(candidates);
    flow.count_asset_users(emptied);
    JAGE_CHECK(emptied.users(kAsset) == 1 && emptied.rows == 0);
    JAGE_CHECK(flow.unload(h) && flow.load_assets(h).empty());
    sc::AssetUsers gone(candidates);
    flow.count_asset_users(gone);
    JAGE_CHECK(gone.users(kAsset) == 0 && gone.users(sc::scene_asset_id("held")) == 0);
    (void)p::remove_directory(fx.root);
}

// A release reads the rows that changed since they were read: as few in a world four times as large, none when nothing changed.
JAGE_TEST(flow, a_release_reads_the_rows_that_changed_and_not_the_world) {
    constexpr std::uint64_t kBulk = 0x5e1ea5e0000007a1ull, kSmall = 0x5e1ea5e0000007a2ull, kWritten = 0x5e1ea5e0000007a3ull, kMade = 0x5e1ea5e0000007a4ull, kLast = 0x5e1ea5e0000007a5ull;
    for (const int bulk : {3000, 12000}) {
        Fixture fx = make_fixture("flow-release-rows");
        holder_scene(fx, "small", 1, kSmall, kSmall);
        std::string error;
        JAGE_CHECK(fx.project.save(error));
        ecs::World world;
        sc::SceneManager flow(world, std::move(fx.project));
        std::vector<ecs::Entity> rows;
        for (int i = 0; i < bulk; ++i) {
            rows.push_back(world.create());
            world.add(rows.back(), ecs::type_id<AssetHolder>());
            world.get<AssetHolder>(rows.back())->asset.id = i + 1 == bulk ? kLast : kBulk;
        }
        sc::SceneManager::ReleaseHooks hooks;
        hooks.candidates = [&] { return std::vector<std::uint64_t>{kBulk, kSmall, kWritten, kMade, kLast}; };
        sc::AssetUsers result;
        std::size_t finished = 0;
        hooks.finish = [&](sc::AssetUsers& u) { result = u; ++finished; };
        flow.set_release_hooks(std::move(hooks));
        std::vector<sc::Issue> issues;
        const sc::SceneHandle small = flow.load("small", sc::LoadMode::Additive, issues);
        JAGE_CHECK(small.valid());
        std::uint64_t first = 0, read = 0;
        for (int i = 0; i < 3; ++i) {
            world.advance_tick();
            flow.frame();
            first += flow.release_rows_last_frame();
        }
        finished = 0;
        std::size_t widest_chunk = 0;
        {
            ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<AssetHolder>()}, {}, {}, {}, true});
            for (ecs::ChunkView& v : q.chunks()) widest_chunk = std::max<std::size_t>(widest_chunk, v.count);
        }
        world.get<AssetHolder>(rows.front())->asset.id = kWritten;
        const ecs::Entity made = world.create();
        world.add(made, ecs::type_id<AssetHolder>());
        world.get<AssetHolder>(made)->asset.id = kMade;
        for (std::size_t i = 1; i < 20; ++i) world.destroy(rows[i]);
        JAGE_CHECK(flow.unload_async(small));
        for (int i = 0; i < 1000 && finished == 0; ++i) {
            world.advance_tick();
            flow.frame();
            read += flow.release_rows_last_frame();
        }
        JAGE_CHECK(finished == 1 && result.users(kBulk) == static_cast<std::uint32_t>(bulk) - 21 && result.users(kSmall) == 0);
        JAGE_CHECK(result.users(kWritten) == 1 && result.users(kMade) == 1 && result.users(kLast) == 1);
        (void)flow.release_unused();
        std::printf("    %d rows: %llu read as they came, %llu for the release of what changed, %llu for the next one, a chunk holds %zu\n", bulk, static_cast<unsigned long long>(first),
                    static_cast<unsigned long long>(read), static_cast<unsigned long long>(result.rows), widest_chunk);
        JAGE_CHECK(read != 0 && read <= 4 * widest_chunk);
        JAGE_CHECK(finished == 2 && result.rows == 0 && result.users(kMade) == 1 && first >= static_cast<std::uint64_t>(bulk));
        (void)p::remove_directory(fx.root);
    }
}

// A restore replaces every chunk and its change versions: the counts are those of the restored world.
JAGE_TEST(flow, a_restored_world_keeps_the_assets_it_names) {
    constexpr std::uint64_t kBulk = 0x5e1ea5e0000008a1ull, kRestored = 0x5e1ea5e0000008a2ull;
    ecs::World world;
    const ecs::Entity named = world.create();
    world.add(named, ecs::type_id<AssetHolder>());
    world.get<AssetHolder>(named)->asset.id = kRestored;
    for (int i = 0; i < 600; ++i) {
        const ecs::Entity e = world.create();
        world.add(e, ecs::type_id<OtherHolder>());
        world.get<OtherHolder>(e)->asset.id = kBulk;
    }
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(ecs::capture(world, bytes, error));
    const std::shared_ptr<const ecs::Snapshot> snap = ecs::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return;
    const std::vector<std::uint64_t> candidates{kBulk, kRestored};
    world.get<AssetHolder>(named)->asset.id = kBulk;
    for (int i = 0; i < 3; ++i) world.advance_tick();
    sc::AssetUsers before(candidates), after(candidates);
    sc::count_asset_users(world, before);
    JAGE_CHECK(before.users(kRestored) == 0 && before.users(kBulk) == 601);
    JAGE_CHECK(ecs::restore(world, *snap, error));
    sc::count_asset_users(world, after);
    JAGE_CHECK(after.users(kRestored) == 1 && after.users(kBulk) == 600);
}

// Code that holds a component over a count and writes it in the same tick is in the next count, which reads it once more.
JAGE_TEST(flow, a_reference_written_behind_a_count_in_its_tick_is_in_the_next_one) {
    constexpr std::uint64_t kFirst = 0x5e1ea5e0000009a1ull, kSecond = 0x5e1ea5e0000009a2ull;
    ecs::World world;
    const ecs::Entity e = world.create();
    world.add(e, ecs::type_id<AssetHolder>());
    world.advance_tick();
    AssetHolder* held = world.get<AssetHolder>(e);
    held->asset.id = kFirst;
    const std::vector<std::uint64_t> candidates{kFirst, kSecond};
    sc::AssetUsers during(candidates), next(candidates), later(candidates);
    sc::count_asset_users(world, during);
    held->asset.id = kSecond;
    world.advance_tick();
    sc::count_asset_users(world, next);
    JAGE_CHECK(during.users(kFirst) == 1 && next.users(kFirst) == 0 && next.users(kSecond) == 1);
    sc::count_asset_users(world, later);
    JAGE_CHECK(later.rows == 0 && later.users(kSecond) == 1);
}

// The kept counts against a walk over every row, along many random changes of a world.
JAGE_TEST(flow, the_kept_users_of_a_world_are_those_a_walk_over_its_rows_finds) {
    constexpr std::uint64_t kIds = 24, kBase = 0x5e1ea5e000000b00ull;
    std::vector<std::uint64_t> candidates;
    for (std::uint64_t i = 1; i <= kIds; ++i) candidates.push_back(kBase + i);
    ecs::World world;
    std::vector<ecs::Entity> all;
    std::uint64_t state = 0x9e3779b97f4a7c15ull;
    const auto pick = [&](std::uint64_t n) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return (state >> 33) % n;
    };
    const auto any_id = [&] { return pick(6) == 0 ? std::uint64_t{0} : kBase + 1 + pick(kIds + 4); };  // some name no candidate, some nothing
    std::shared_ptr<const ecs::Snapshot> snap;
    std::vector<ecs::Entity> snapped;
    std::string error;
    std::size_t checks = 0, wrong = 0;
    for (int step = 0; step < 6000; ++step) {
        const std::uint64_t op = pick(100);
        const ecs::Entity e = all.empty() ? ecs::Entity{} : all[pick(all.size())];
        if (op < 34 || all.empty()) {
            all.push_back(world.create());
            world.add(all.back(), ecs::type_id<AssetHolder>());
            world.get<AssetHolder>(all.back())->asset.id = any_id();
            if (pick(2) == 0) { world.add(all.back(), ecs::type_id<OtherHolder>()); world.get<OtherHolder>(all.back())->asset.id = any_id(); }
        } else if (op < 46) {
            if (AssetHolder* h = world.get<AssetHolder>(e)) h->asset.id = any_id();
        } else if (op < 56) {
            if (AssetHolder* h = world.get<AssetHolder>(e)) {
                h->more.clear();
                for (std::uint64_t n = pick(5); n != 0; --n) h->more.push_back(s::AssetRef<HeldTag>{any_id()});
            }
        } else if (op < 72) {
            world.destroy(e);
            std::erase(all, e);
        } else if (op < 78) {
            if (world.has(e, ecs::type_id<OtherHolder>())) world.remove(e, ecs::type_id<OtherHolder>());
            else { world.add(e, ecs::type_id<OtherHolder>()); world.get<OtherHolder>(e)->asset.id = any_id(); }
        } else if (op < 82) {
            world.set_enabled(e, !world.enabled(e));
        } else if (op < 86) {
            all.push_back(world.instantiate(e));
        } else if (op < 98) {
            if (pick(2) == 0) world.advance_tick();
            (void)sc::note_asset_users(world);
        } else if (pick(12) == 0) {
            ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<OtherHolder>()}, {}, {}, {}, true});
            (void)q.destroy_entities();
            std::erase_if(all, [&](ecs::Entity o) { return !world.alive(o); });
        } else if (snap == nullptr) {
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(ecs::capture(world, bytes, error));
            snap = ecs::Snapshot::open(std::move(bytes), error);
            snapped = all;
        } else if (pick(8) == 0) {
            JAGE_CHECK(ecs::restore(world, *snap, error));
            all = snapped;
        }
        if (pick(5) != 0) continue;
        sc::AssetUsers kept(candidates);
        sc::count_asset_users(world, kept);
        std::map<std::uint64_t, std::uint32_t> found;
        const auto walk = [&](ecs::TypeId type, auto&& each) {
            ecs::Query q(world, ecs::QueryDesc{{type}, {}, {}, {}, true});
            for (ecs::ChunkView& v : q.chunks()) each(v);
        };
        walk(ecs::type_id<AssetHolder>(), [&](ecs::ChunkView& v) {
            for (const AssetHolder& h : v.get_read<AssetHolder>()) { ++found[h.asset.id]; for (const auto& m : h.more) ++found[m.id]; }
        });
        walk(ecs::type_id<OtherHolder>(), [&](ecs::ChunkView& v) { for (const OtherHolder& h : v.get_read<OtherHolder>()) ++found[h.asset.id]; });
        ++checks;
        for (const std::uint64_t id : candidates) if (kept.users(id) != found[id]) ++wrong;
    }
    std::printf("    %zu entities at the end, %zu counts, %zu users apart from the walk\n", world.entity_count(), checks, wrong);
    JAGE_CHECK(checks > 1000 && wrong == 0);
}

// a world-wide setting a scene document keeps as a singleton, as the Environment is
struct FlowWeather {
    float wind = 0;
    std::int32_t gusts = 0;
};
JAGE_COMPONENT(FlowWeather, 1) { JAGE_FIELD(wind); JAGE_FIELD(gusts); }

// A scene's singletons are entities of the scene: the systems that query them find the document's values until the scene unloads.
JAGE_TEST(flow, a_scenes_singletons_become_entities_of_the_scene_and_leave_with_it) {
    Fixture fx = make_fixture("flow-singletons");
    fx.scene("storm", 2, false, 0);
    sc::Document storm;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(storm.load(scene_dir(fx.project, "storm"), issues));
    j::Value weather;
    j::ParseError perr;
    JAGE_CHECK(j::parse(R"({ "wind": 7.5, "gusts": 3 })", weather, perr));
    storm.singletons()["FlowWeather"] = weather;
    storm.singletons()["NoSuchSetting"] = j::Value(j::Object{});
    JAGE_CHECK(storm.save(scene_dir(fx.project, "storm"), issues));
    std::vector<sc::Issue> invalid;
    storm.validate(invalid);
    JAGE_CHECK(invalid.size() == 1 && invalid[0].component == "NoSuchSetting" && invalid[0].message == "unknown singleton");
    std::string error;
    JAGE_CHECK(fx.project.save(error));
    ecs::World world;
    sc::SceneManager flow(world, fx.project);
    JAGE_CHECK(flow.boot(issues) && issues.empty());
    const auto weathers = [&] {
        std::vector<ecs::Entity> found;
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<FlowWeather>()}, {}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) { for (std::uint32_t row = 0; row < v.count; ++row) found.push_back(v.entities()[row]); });
        return found;
    };
    JAGE_CHECK(weathers().empty());
    const sc::SceneHandle h = flow.load("storm", sc::LoadMode::Additive, issues);
    JAGE_CHECK(h.valid() && flow.scene(h)->entities.size() == 3);
    const std::vector<ecs::Entity> found = weathers();
    JAGE_CHECK(found.size() == 1);
    if (found.size() != 1) { (void)p::remove_directory(fx.root); return; }
    JAGE_CHECK(flow.owner_of(found[0]) == h);
    const FlowWeather* w = world.get_read<FlowWeather>(found[0]);
    JAGE_CHECK(w != nullptr && w->wind == 7.5f && w->gusts == 3);
    const auto name = flow.scene(h)->names.find(found[0].id());
    JAGE_CHECK(name != flow.scene(h)->names.end() && name->second == "FlowWeather");
    bool named = false, twice = false;
    for (const sc::Issue& i : flow.scene(h)->issues) named = named || (i.component == "NoSuchSetting" && i.message == "singleton of a type that is not a component, skipped");
    JAGE_CHECK(named);
    // a second scene with the same singleton says so; each leaves with its own scene
    const sc::SceneHandle again = flow.load("storm", sc::LoadMode::Additive, issues);
    JAGE_CHECK(again.valid() && weathers().size() == 2);
    if (again.valid()) for (const sc::Issue& i : flow.scene(again)->issues) twice = twice || (i.component == "FlowWeather" && i.message == "another scene in the world carries this singleton already; the first one in the world applies");
    JAGE_CHECK(twice && flow.unload(again) && weathers().size() == 1);
    JAGE_CHECK(flow.unload(h) && weathers().empty());
    (void)p::remove_directory(fx.root);
}

JAGE_TEST(flow, affine_transform_validates_round_trips_and_refuses_singular_or_non_finite) {
    sc::Document doc;
    sc::Entity& e = doc.create("Mirrored", {});
    j::Value affine, singular;
    j::ParseError perr;
    JAGE_CHECK(j::parse(R"({ "matrix": [-1, 0, 0, 0.5, 1, 0, 0, 0, 1, 3, 4, 5] })", affine, perr));
    e.components["AffineTransform"] = affine;
    std::vector<sc::Issue> issues;
    doc.validate(issues);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(j::parse(R"({ "matrix": [1, 0, 0, 2, 0, 0, 0, 0, 1, 0, 0, 0] })", singular, perr));
    e.components["AffineTransform"] = singular;
    issues.clear();
    doc.validate(issues);
    JAGE_CHECK(!issues.empty());
    // empty JSON object {} parses as identity AffineTransform and validates cleanly
    e.components["AffineTransform"] = j::Value(j::Object{});
    double id_m[12] = {};
    JAGE_CHECK(sc::read_affine_json(e.components["AffineTransform"], id_m) && id_m[0] == 1.0 && id_m[4] == 1.0 && id_m[8] == 1.0 && id_m[9] == 0.0);
    issues.clear();
    doc.validate(issues);
    JAGE_CHECK(issues.empty());
}
