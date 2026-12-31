#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/plane.hpp"
#include "jage/physics/tiles.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/parallel.hpp"
#include "jage/streaming/soak.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace sc = jage::scene;
namespace st = jage::streaming;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace e = jage::ecs;

namespace {

// a 2 x 2 world of 64 m cells: three chunks of 20 entities with 10 colliders, the smallest of 1 (the generator's lowest rank), a 9 x 9 terrain each
jage::test::TempDir small_world(const std::string& tag, sc::WorldReport& report) {
    jage::physics::link_physics_components();
    jage::test::TempDir folder_dir(tag, false);
    const std::string& folder = folder_dir.path();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{20, 20, 20, 20, 61};
    spec.colliders = sc::Distribution{10, 10, 10, 10, 31};
    spec.terrain = 9;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(folder, spec, report, error));
    if (!error.empty()) std::printf("generate: %s\n", error.c_str());
    return folder_dir;
}

// the key of the nth chunk with 20 entities, in index order
std::string full_chunk(const sc::WorldReport& report, int nth, std::uint32_t* index = nullptr) {
    for (std::uint32_t k = 0; k < report.entities.size(); ++k)
        if (report.entities[k] == 20 && nth-- == 0) {
            if (index != nullptr) *index = k;
            return sc::WorldGrid{}.key_of(k % 2, k / 2);
        }
    JAGE_CHECK(false);
    return {};
}

sc::WorldGrid grid64() {
    sc::WorldGrid g;
    g.cell = 64;
    g.count_x = g.count_z = 2;
    return g;
}

j::Value defaults_of(const char* type) {
    const jage::schema::Type* t = jage::schema::find_type(type);
    JAGE_CHECK(t != nullptr);
    return jage::schema::to_json(*t, t->defaults, sc::scene_ref_codec());
}

constexpr double kBoxA = 100.1259, kBoxB = 104.372168, kCorner = 0.31338;
constexpr std::uint64_t kFarA = 0x100, kFarB = 0x101, kFarTerrain = 0x4000'0010;

// chunk (0, 0) of a grid starting `origin` metres out: boxes of 2 m at x kBoxA and kBoxB, a 17 x 17 terrain stepping 4 m up after column 8
bool bake_far_chunk(double origin, const std::string& tag, std::vector<std::uint8_t>& out) {
    jage::physics::link_physics_components();
    const jage::test::TempDir dir_tmp_2(tag, false);
    const std::string& dir = dir_tmp_2.path();
    JAGE_CHECK(p::create_directories(dir));
    sc::HeightsHead head;
    head.samples = 17;
    head.spacing = 2;
    head.corner[0] = origin + kCorner;
    head.corner[2] = origin + kCorner;
    head.stable = kFarTerrain;
    std::vector<float> heights(17 * 17);
    for (std::size_t i = 0; i < heights.size(); ++i) heights[i] = i % 17 > 8 ? 4.0f : 0.0f;
    JAGE_CHECK(p::write_file(p::join(dir, std::string(sc::kTerrainFile)), sc::heights_bytes(head, heights)));
    sc::Document doc;
    for (const std::uint64_t stable : {kFarA, kFarB}) {
        sc::Entity& e = doc.create("box", sc::LocalId{}, sc::LocalId{}, stable);
        e.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(origin + (stable == kFarA ? kBoxA : kBoxB)), j::Value(2.0), j::Value(origin + 50.0)})}});
        j::Value collider = defaults_of("Collider");
        collider.set("size", j::Value(j::Array{j::Value(2.0), j::Value(2.0), j::Value(2.0)}));
        e.components["Collider"] = collider;
    }
    sc::WorldGrid grid;
    grid.origin_x = grid.origin_z = origin;
    st::PackageStats stats;
    std::vector<sc::Issue> issues;
    const bool ok = st::bake_server_package(doc, dir, grid, 0, 0, out, stats, issues);
    for (const sc::Issue& i : issues) std::printf("  %s\n", i.text().c_str());
    (void)p::remove_directory(dir);
    return ok;
}

// A version 7 package relabelled as version 4: six sections, and section 3 without the layer head that ends it (no layer names a material).
std::vector<std::uint8_t> as_version_4(const std::vector<std::uint8_t>& bytes) {
    std::vector<std::uint8_t> v4 = bytes;
    const std::uint32_t version = 4, sections = 6;
    std::memcpy(v4.data() + 8, &version, 4);
    std::memcpy(v4.data() + 12, &sections, 4);
    std::uint32_t heights_bytes = 0;
    std::memcpy(&heights_bytes, v4.data() + 64 + 2 * 16 + 12, 4);
    if (heights_bytes != 0) heights_bytes -= static_cast<std::uint32_t>(sizeof(st::TerrainLayersHead));
    std::memcpy(v4.data() + 64 + 2 * 16 + 12, &heights_bytes, 4);
    return v4;
}

bool commit_one(jage::ecs::World& world, jage::physics::PreparedBlock& block, std::string& error) {
    return jage::physics::reserve_static_blocks(world, 1, 1, error) && jage::physics::commit_static_blocks(world, std::span<jage::physics::PreparedBlock>(&block, 1), error);
}

bool bake(const sc::Project& project, const std::string& key, std::vector<std::uint8_t>& out, st::PackageStats& stats) {
    std::uint32_t x = 0, z = 0;
    JAGE_CHECK(grid64().parse_key(key, x, z));
    std::vector<sc::Issue> issues;
    const bool ok = st::bake_server_chunk(project, scene_dir(project, "world/" + key), grid64(), x, z, out, stats, issues);
    for (const sc::Issue& i : issues) std::printf("  %s\n", i.text().c_str());
    return ok;
}

}  // namespace

JAGE_TEST(package, a_chunk_bakes_to_rows_static_records_terrain_and_a_table) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = small_world("streaming-package-a", report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    std::uint32_t k = 0;
    const std::string key = full_chunk(report, 0, &k);
    const std::string dir = scene_dir(project, "world/" + key);
    // one root becomes a moving body: it and the colliders below it stay entities
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(dir, issues));
    sc::Entity& body = *doc.find(doc.roots().front());
    body.components["RigidBody"] = defaults_of("RigidBody");
    const std::uint64_t moving = body.stable;
    std::size_t below = 0;
    for (const sc::LocalId c : body.children) if (doc.find(c)->components.contains("Collider")) ++below;
    JAGE_CHECK(doc.save(dir, issues));
    std::vector<std::uint8_t> a, b;
    st::PackageStats stats;
    JAGE_CHECK(bake(project, key, a, stats) && bake(project, key, b, stats));
    JAGE_CHECK(a == b);
    st::ServerPackage pkg;
    JAGE_CHECK(st::decode_server_package(a, pkg, error));
    const double cx = 64.0 * (k % 2), cz = 64.0 * (k / 2);
    JAGE_CHECK(pkg.header.x == k % 2 && pkg.header.z == k / 2);
    JAGE_CHECK(pkg.header.rows + pkg.header.statics + pkg.header.dropped == report.entities[k]);
    JAGE_CHECK(pkg.header.rows == 1 + below);
    JAGE_CHECK(pkg.header.statics == report.colliders[k] - 1 - below);
    JAGE_CHECK(pkg.statics_head.origin[0] == cx && pkg.statics_head.origin[2] == cz);
    for (std::size_t i = 1; i < pkg.statics.size(); ++i) JAGE_CHECK(pkg.statics[i - 1].stable < pkg.statics[i].stable);
    // a static record's matrix is its world matrix by columns, its translation from the block's origin, rounded once
    for (const sc::LocalId id : doc.all()) {
        const sc::Entity* e = doc.find(id);
        const st::StableEntry* entry = pkg.find(e->stable);
        if (entry == nullptr || entry->kind != static_cast<std::uint32_t>(st::StableKind::Static) || e->parent.valid()) continue;
        const j::Value* pos = e->components.at("Transform").find("position");
        const st::StaticRecord& r = pkg.statics[entry->index];
        JAGE_CHECK(r.stable == e->stable && r.matrix[9] == static_cast<float>(pos->as_array()[0].as_double() - cx) && r.matrix[11] == static_cast<float>(pos->as_array()[2].as_double() - cz));
        JAGE_CHECK(r.shape == 0 && r.matrix[0] == 1.0f && r.matrix[4] == 1.0f && r.matrix[1] == 0.0f && r.mesh == 0);
    }
    // the terrain's head is the chunk's terrain.heights head byte for byte; its samples travel as the saved heightfield alone
    std::vector<std::uint8_t> terrain;
    JAGE_CHECK(p::read_file(p::join(dir, "terrain.heights"), terrain));
    JAGE_CHECK(pkg.header.samples == 9 && pkg.heights.empty() && stats.heightfield_bytes == 64 + 32 + sizeof(st::TerrainLayersHead) && std::memcmp(&pkg.heights_head, terrain.data(), 64) == 0);
    const st::StableEntry* ground = pkg.find(pkg.heights_head.stable);
    JAGE_CHECK(ground != nullptr && ground->kind == static_cast<std::uint32_t>(st::StableKind::Terrain));
    // the block's shapes saved beside the records: the terrain and one layer group
    JAGE_CHECK(!pkg.shapes.empty() && pkg.shapes_format == jage::physics::static_block_format() && stats.shape_bytes == pkg.shapes.size());
    // the commit: every row with its stable id, the body found through the table
    jage::ecs::World world;
    std::vector<jage::ecs::Entity> rows;
    JAGE_CHECK(st::commit_server_package(world, pkg, rows, error));
    JAGE_CHECK(rows.size() == pkg.header.rows);
    const st::StableEntry* m = pkg.find(moving);
    JAGE_CHECK(m != nullptr && m->kind == static_cast<std::uint32_t>(st::StableKind::Row));
    if (m != nullptr) JAGE_CHECK(world.get_read<jage::ecs::StableId>(rows[m->index])->value == moving);
    JAGE_CHECK(pkg.find(1) == nullptr);
    (void)p::remove_directory(folder);
}

// Bug: the editor's first frame started the job pool while stale chunks baked on plain threads, and the next bake stopped the process.
JAGE_TEST(package, a_chunk_loop_ends_its_bakes_when_a_job_pool_starts_meanwhile) {
    const bool ran = jage::jobs::started();
    const unsigned workers = jage::jobs::worker_count();
    if (ran) jage::jobs::stop();
    struct Shared { std::atomic<bool> baking{false}, pool{false}; std::atomic<int> placed{0}; } shared;
    p::ThreadHandle loop;
    const bool begun = p::start_thread_with_stack(p::ThreadKind::Work, p::kJobWorkerStackBytes, [](void* arg) {
        Shared& m = *static_cast<Shared*>(arg);
        const jage::schema::ReadScope scope("test");
        st::for_each_chunk(4, 2, "jage-chunk-bake", [&m](std::size_t i) {
            e::World world;
            const e::Entity stone = world.create<sc::Transform>();
            world.get<sc::Transform>(stone)->position.x = static_cast<float>(i + 1);
            m.baking.store(true);
            for (const jage::test::HangDeadline deadline; !m.pool.load() && deadline.open();) p::sleep_ns(100'000);
            sc::TransformSystem transforms;
            (void)transforms.update(world);
            const sc::LocalToWorld* at = world.get_read<sc::LocalToWorld>(stone);
            const bool moved = at != nullptr && at->value.m[12] == static_cast<float>(i + 1);
            e::Query stones(world, e::QueryDesc{.all = {e::type_id<sc::Transform>()}});
            stones.set_enabled(false);
            if (moved && !world.enabled(stone)) m.placed.fetch_add(1);
        });
    }, &shared, loop);
    JAGE_CHECK(begun);
    if (begun) {
        for (const jage::test::HangDeadline deadline; !shared.baking.load() && deadline.open();) p::sleep_ns(100'000);
        jage::jobs::start(4);
        shared.pool.store(true);
        p::join_thread(loop);
        JAGE_CHECK(shared.placed.load() == 4);
        jage::jobs::stop();
    }
    if (ran) jage::jobs::start(workers);
}

JAGE_TEST(package, a_reference_into_the_always_loaded_set_resolves_at_the_commit) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = small_world("streaming-package-ref", report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    sc::Document world_doc, chunk;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(world_doc.load(scene_dir(project, "world"), issues));
    const std::string key = full_chunk(report, 1);
    const std::string dir = scene_dir(project, "world/" + key);
    JAGE_CHECK(chunk.load(dir, issues));
    const std::uint64_t anchor = world_doc.find(world_doc.roots().front())->stable;
    sc::Entity& follower = chunk.create("follower", {});
    follower.components["Transform"] = chunk.find(chunk.roots().front())->components.at("Transform");
    j::Value follow = defaults_of("FollowCamera");
    follow.set("target", j::Value(sc::stable_ref_text(anchor)));
    follower.components["FollowCamera"] = follow;
    JAGE_CHECK(chunk.save(dir, issues));
    std::vector<std::uint8_t> bytes;
    st::PackageStats stats;
    JAGE_CHECK(bake(project, key, bytes, stats));
    st::ServerPackage pkg;
    JAGE_CHECK(st::decode_server_package(bytes, pkg, error));
    JAGE_CHECK(pkg.header.externals == 1 && pkg.referrers.size() == 1);
    // without the always-loaded set the chunk loads with the reference empty
    jage::ecs::World empty;
    std::vector<jage::ecs::Entity> rows;
    JAGE_CHECK(st::commit_server_package(empty, pkg, rows, error) && !jage::ecs::find_stable(empty, anchor).valid());
    if (const st::StableEntry* f = pkg.find(follower.stable); f != nullptr && f->index < rows.size()) {
        const jage::schema::Type* t = jage::schema::find_type("FollowCamera");
        const void* v = empty.get_read(rows[f->index], t->hash);
        JAGE_CHECK(v != nullptr);
        jage::schema::EntityRef ref{};
        for (const jage::schema::Field& fl : t->fields) if (v != nullptr && fl.name == "target") std::memcpy(&ref, static_cast<const std::uint8_t*>(v) + fl.offset, sizeof ref);
        JAGE_CHECK(!empty.alive(jage::ecs::Entity::from_id(ref.id)));
    }
    // with it, the reference names the live root and the stand-in row is gone
    jage::ecs::World world;
    const sc::Instantiated always = sc::instantiate(world_doc, world);
    JAGE_CHECK(always.issues.empty());
    JAGE_CHECK(st::commit_server_package(world, pkg, rows, error));
    const st::StableEntry* f = pkg.find(follower.stable);
    JAGE_CHECK(f != nullptr);
    if (f != nullptr) {
        const jage::schema::Type* t = jage::schema::find_type("FollowCamera");
        const void* v = world.get_read(rows[f->index], t->hash);
        JAGE_CHECK(v != nullptr);
        const jage::schema::Field* target = nullptr;
        for (const jage::schema::Field& fl : t->fields) if (fl.name == "target") target = &fl;
        jage::schema::EntityRef ref;
        std::memcpy(&ref, static_cast<const std::uint8_t*>(v) + target->offset, sizeof ref);
        JAGE_CHECK(ref.id == always.order.front().id());
    }
    const st::StableEntry* ext = pkg.find(anchor);
    JAGE_CHECK(ext != nullptr && ext->kind == static_cast<std::uint32_t>(st::StableKind::External) && !rows[ext->index].valid());
    (void)p::remove_directory(folder);
}

JAGE_TEST(package, client_types_and_entities_without_state_stay_out) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = small_world("streaming-package-client", report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    const jage::schema::Type* client = jage::schema::find_type("StreamingTestClientOnly");
    JAGE_CHECK(client != nullptr && client->client && !st::is_server_component(*client));
    JAGE_CHECK(st::is_server_component(*jage::schema::find_type("RigidBody")) && st::is_server_component(*jage::schema::find_type("Transform")));
    const std::string key = full_chunk(report, 2);
    const std::string dir = scene_dir(project, "world/" + key);
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(dir, issues));
    // a client type alone makes no row; beside server state it is left out of the row
    sc::Entity& shown = *doc.find(doc.roots().back());
    shown.components["StreamingTestClientOnly"] = defaults_of("StreamingTestClientOnly");
    sc::Entity& both = *doc.find(doc.roots().front());
    both.components["StreamingTestClientOnly"] = defaults_of("StreamingTestClientOnly");
    both.components["RigidBody"] = defaults_of("RigidBody");
    JAGE_CHECK(doc.save(dir, issues));
    std::vector<std::uint8_t> bytes;
    st::PackageStats stats;
    JAGE_CHECK(bake(project, key, bytes, stats));
    st::ServerPackage pkg;
    JAGE_CHECK(st::decode_server_package(bytes, pkg, error));
    const st::StableEntry* s = pkg.find(shown.stable);
    JAGE_CHECK(s == nullptr || s->kind == static_cast<std::uint32_t>(st::StableKind::Static));
    jage::ecs::World world;
    std::vector<jage::ecs::Entity> rows;
    JAGE_CHECK(st::commit_server_package(world, pkg, rows, error));
    const st::StableEntry* b = pkg.find(both.stable);
    JAGE_CHECK(b != nullptr && b->kind == static_cast<std::uint32_t>(st::StableKind::Row));
    if (b != nullptr) JAGE_CHECK(world.get_read(rows[b->index], client->hash) == nullptr && world.get_read(rows[b->index], jage::schema::find_type("RigidBody")->hash) != nullptr);
    (void)p::remove_directory(folder);
}

// Bug: a chunk's singletons became rows of its server package: a client one (an Environment) no server loads, a server one once per chunk.
JAGE_TEST(package, a_chunks_singletons_stay_out_of_its_server_package) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = small_world("streaming-package-singleton", report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    const jage::schema::Type* client = jage::schema::find_type("StreamingTestClientOnly");
    JAGE_CHECK(client != nullptr);
    if (client == nullptr) return;
    const std::string key = full_chunk(report, 0);
    const std::string dir = scene_dir(project, "world/" + key);
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(dir, issues));
    std::vector<std::uint8_t> plain, with;
    st::PackageStats stats;
    JAGE_CHECK(bake(project, key, plain, stats));
    doc.singletons()["StreamingTestClientOnly"] = defaults_of("StreamingTestClientOnly");
    doc.singletons()["RigidBody"] = defaults_of("RigidBody");
    JAGE_CHECK(doc.save(dir, issues));
    JAGE_CHECK(bake(project, key, with, stats));
    st::ServerPackage a, b;
    JAGE_CHECK(st::decode_server_package(plain, a, error) && st::decode_server_package(with, b, error) && a.header.rows == b.header.rows);
    jage::ecs::World world;
    std::vector<jage::ecs::Entity> rows;
    JAGE_CHECK(st::commit_server_package(world, b, rows, error));
    std::size_t carried = 0;
    jage::ecs::Query q(world, jage::ecs::QueryDesc{{client->hash}, {}, {}, {}, false});
    q.each_chunk([&](jage::ecs::ChunkView& v) { carried += v.count; });
    jage::ecs::Query bodies(world, jage::ecs::QueryDesc{{jage::schema::find_type("RigidBody")->hash}, {}, {}, {}, false});
    std::size_t with_body = 0, plain_bodies = 0;
    bodies.each_chunk([&](jage::ecs::ChunkView& v) { with_body += v.count; });
    jage::ecs::World before;
    JAGE_CHECK(st::commit_server_package(before, a, rows, error));
    jage::ecs::Query bodies_before(before, jage::ecs::QueryDesc{{jage::schema::find_type("RigidBody")->hash}, {}, {}, {}, false});
    bodies_before.each_chunk([&](jage::ecs::ChunkView& v) { plain_bodies += v.count; });
    JAGE_CHECK(carried == 0 && with_body == plain_bodies);
    (void)p::remove_directory(folder);
}

JAGE_TEST(package, a_damaged_package_is_refused_naming_the_fault) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = small_world("streaming-package-damaged", report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    std::vector<std::uint8_t> good;
    st::PackageStats stats;
    std::uint32_t k = 0;
    const std::string key = full_chunk(report, 0, &k);
    JAGE_CHECK(bake(project, key, good, stats));
    st::ServerPackage pkg;
    JAGE_CHECK(st::decode_server_package(good, pkg, error) && pkg.statics.size() >= 2);
    const auto refused = [&](std::vector<std::uint8_t> bytes, const char* expect) {
        st::ServerPackage out;
        std::string why;
        const bool ok = st::decode_server_package(bytes, out, why);
        if (ok || why.find(expect) == std::string::npos) std::printf("expected a refusal with '%s', got '%s'\n", expect, why.c_str());
        return !ok && why.find(expect) != std::string::npos;
    };
    std::vector<std::uint8_t> bad = good;
    bad[0] = 'X';
    JAGE_CHECK(refused(bad, "magic"));
    bad = good;
    bad[8] = 9;
    JAGE_CHECK(refused(bad, "version"));
    bad[8] = 3;
    JAGE_CHECK(refused(bad, "reads 4 to 8"));
    JAGE_CHECK(refused(std::vector<std::uint8_t>(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(good.size() / 2)), "outside the package"));
    // two static records swapped: the order the stable-id search relies on
    bad = good;
    const std::size_t first = static_cast<std::size_t>(reinterpret_cast<const std::uint8_t*>(pkg.statics.data()) - good.data());
    std::swap_ranges(bad.begin() + static_cast<std::ptrdiff_t>(first), bad.begin() + static_cast<std::ptrdiff_t>(first + 128), bad.begin() + static_cast<std::ptrdiff_t>(first + 128));
    JAGE_CHECK(refused(bad, "static record 1"));
    // the terrain: samples past a tile's (whose square times four wraps 64 bits), a heights head with a NaN spacing
    JAGE_CHECK(pkg.header.samples == 9);
    std::uint32_t table[4];
    std::memcpy(table, good.data() + sizeof(st::PackageHeader) + 2 * 16, sizeof table);
    const std::size_t heights_head = table[2];
    bad = good;
    const std::uint32_t huge = 0x80000000u;
    std::memcpy(bad.data() + offsetof(st::PackageHeader, samples), &huge, 4);
    std::memcpy(bad.data() + sizeof(st::PackageHeader) + 2 * 16 + 4, &huge, 4);
    std::memcpy(bad.data() + heights_head + offsetof(sc::HeightsHead, samples), &huge, 4);
    JAGE_CHECK(refused(bad, "samples per axis"));
    bad = good;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(bad.data() + heights_head + offsetof(sc::HeightsHead, spacing), &nan, 4);
    JAGE_CHECK(refused(bad, "heights head"));
    // a bad terrain file refuses the chunk's bake
    std::vector<std::uint8_t> terrain;
    const std::string file = p::join(scene_dir(project, "world/" + key), "terrain.heights");
    JAGE_CHECK(p::read_file(file, terrain));
    terrain.pop_back();
    JAGE_CHECK(p::write_file(file, terrain));
    std::vector<std::uint8_t> out;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(!st::bake_server_chunk(project, scene_dir(project, "world/" + key), grid64(), k % 2, k / 2, out, stats, issues));
    JAGE_CHECK(!issues.empty() && issues.front().message.find("terrain.heights") != std::string::npos);
    (void)p::remove_directory(folder);
}

JAGE_TEST(package, packages_read_from_bytes_on_8_and_are_refused_on_4) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = small_world("streaming-package-on-8", report);
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder_dir.path(), error));
    std::uint32_t k = 0;
    const std::string key = full_chunk(report, 0, &k);
    std::vector<std::uint8_t> server, client;
    st::PackageStats stats;
    st::ClientStats client_stats;
    std::vector<sc::Issue> issues;
    sc::Document world;
    JAGE_CHECK(world.load(scene_dir(project, "world"), issues) && world.terrain().set);
    // a client package codes the ground on the world's grid
    st::ChunkSlot slot = st::ChunkSlot::cell(world.grid(), k % 2, k / 2);
    slot.grid = &world.grid();
    slot.terrain = &world.terrain();
    issues.clear();
    JAGE_CHECK(bake(project, key, server, stats) && st::bake_client_chunk(project, scene_dir(project, "world/" + key), slot, client, client_stats, issues));
    for (const sc::Issue& i : issues) std::printf("  %s\n", i.text().c_str());
    struct alignas(16) Sixteen { std::uint8_t bytes[16]; };
    std::vector<Sixteen> room(std::max(server.size(), client.size()) / 16 + 2);
    const auto shifted = [&](const std::vector<std::uint8_t>& from, std::size_t by) {
        std::uint8_t* to = reinterpret_cast<std::uint8_t*>(room.data()) + by;
        std::memcpy(to, from.data(), from.size());
        return std::span<const std::uint8_t>(to, from.size());
    };
    // what a 32-bit allocator gives
    st::ServerPackage on_16, on_8;
    JAGE_CHECK(st::decode_server_package(shifted(server, 0), on_16, error));
    const std::size_t statics = on_16.statics.size(), stable = on_16.stable.size();
    JAGE_CHECK(st::decode_server_package(shifted(server, 8), on_8, error) && on_8.statics.size() == statics && on_8.stable.size() == stable && statics != 0 && stable != 0);
    st::ClientPackage client_on_8;
    JAGE_CHECK(st::decode_client_package(shifted(client, 8), client_on_8, error) && !client_on_8.entities.empty());
    JAGE_CHECK(!st::decode_server_package(shifted(server, 4), on_8, error) && error == "the package bytes do not start on 8 bytes");
    JAGE_CHECK(!st::decode_client_package(shifted(client, 4), client_on_8, error) && error == "the package bytes do not start on 8 bytes");
}

JAGE_TEST(package, the_derivation_key_follows_the_chunk_the_schema_and_the_grid) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = small_world("streaming-package-key", report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    const jage::core::Sha256 schema = st::server_schema_fingerprint();
    JAGE_CHECK(schema == st::server_schema_fingerprint());
    const jage::core::Sha256 context = st::bake_context(grid64(), schema);
    const std::string ka_key = full_chunk(report, 0), kb_key = full_chunk(report, 1);
    const std::string a = scene_dir(project, "world/" + ka_key), b = scene_dir(project, "world/" + kb_key);
    const jage::core::Sha256 ka = st::package_key(context, ka_key, sc::directory_digest(a)), kb = st::package_key(context, kb_key, sc::directory_digest(b));
    JAGE_CHECK(!(ka == kb));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(a, issues));
    doc.find(doc.roots().front())->components["Transform"].set("position", j::Value(j::Array{j::Value(5.0), j::Value(0.0), j::Value(5.0)}));
    JAGE_CHECK(doc.save(a, issues));
    JAGE_CHECK(!(st::package_key(context, ka_key, sc::directory_digest(a)) == ka));
    JAGE_CHECK(st::package_key(context, kb_key, sc::directory_digest(b)) == kb);
    sc::WorldGrid moved = grid64();
    moved.origin_x = 1;
    JAGE_CHECK(!(st::package_key(st::bake_context(moved, schema), kb_key, sc::directory_digest(b)) == kb));
    (void)p::remove_directory(folder);
}

JAGE_TEST(package, a_version_5_index_carries_each_chunks_package_and_version_1_still_reads) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = small_world("streaming-package-index", report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    st::BuildResult r;
    JAGE_CHECK(st::build_world_index(project, "world", st::BuildOptions{}, r, error) && r.errors() == 0 && r.digests.size() == 4);
    st::WorldIndex plain;
    JAGE_CHECK(st::WorldIndex::parse(r.bytes, plain, error) && plain.version() == st::kIndexVersionFlippedMaterials && !plain.has_target(st::PackageTarget::Server));
    JAGE_CHECK(plain.package(st::PackageTarget::Server, 0) == nullptr);
    st::TargetPackages t;
    t.chunks.resize(4);
    for (std::uint32_t k = 0; k < 4; ++k) {
        if (k == 2) continue;
        const jage::core::Sha256 h = jage::core::sha256(std::string_view(plain.name(k)));
        std::memcpy(t.chunks[k].sha256, h.bytes.data(), 32);
        t.chunks[k].stored = 1000 + k;
    }
    std::vector<std::uint8_t> with_pkg;
    JAGE_CHECK(st::index_with_packages(r.bytes, std::span<const st::TargetPackages>(&t, 1), with_pkg, error));
    st::WorldIndex w;
    JAGE_CHECK(st::WorldIndex::parse(with_pkg, w, error) && w.version() == st::kIndexVersionFlippedMaterials && w.has_target(st::PackageTarget::Server) && !w.has_target(st::PackageTarget::Client) && w.has_materials());
    JAGE_CHECK(w.chunk_count() == plain.chunk_count() && w.portal_count() == plain.portal_count());
    for (std::uint32_t k = 0; k < 4; ++k) {
        JAGE_CHECK(std::memcmp(&w.record(k), &plain.record(k), sizeof(st::ChunkRecord)) == 0);
        const st::PackageEntry* e = w.package(st::PackageTarget::Server, k);
        JAGE_CHECK(e != nullptr && e->present() == (k != 2));
        if (e != nullptr && k != 2) JAGE_CHECK(e->stored == 1000 + k && std::memcmp(e->sha256, t.chunks[k].sha256, 32) == 0);
    }
    JAGE_CHECK(st::index_json(w).find("chunks")->as_array()[0].find("packages") != nullptr);
    // without targets the bytes stay a version 5 index, byte for byte
    std::vector<std::uint8_t> same;
    JAGE_CHECK(st::index_with_packages(r.bytes, {}, same, error) && same == r.bytes);
    // a version 1 index still reads, upgrades to version 2 with packages, and never holds section 5 as version 1
    std::vector<std::uint8_t> v1(r.bytes.begin(), r.bytes.begin() + static_cast<std::ptrdiff_t>(st::kHeaderBytes));
    const std::uint32_t one = 1, sec4 = 4;
    std::memcpy(v1.data() + 8, &one, 4);
    std::memcpy(v1.data() + 20, &sec4, 4);
    v1.resize(st::kHeaderBytes + 4 * st::kSectionEntryBytes, 0);
    for (std::uint32_t s = 0; s < 4; ++s) {
        std::uint32_t e[4]{};
        std::memcpy(e, r.bytes.data() + st::kHeaderBytes + s * st::kSectionEntryBytes, 16);
        while (v1.size() % 8 != 0) v1.push_back(0);
        const auto off = static_cast<std::uint32_t>(v1.size());
        v1.insert(v1.end(), r.bytes.begin() + static_cast<std::ptrdiff_t>(e[2]), r.bytes.begin() + static_cast<std::ptrdiff_t>(e[2] + e[3]));
        e[2] = off;
        std::memcpy(v1.data() + st::kHeaderBytes + s * st::kSectionEntryBytes, e, 16);
    }
    while (v1.size() % 8 != 0) v1.push_back(0);
    const jage::core::Sha256 h1 = jage::core::sha256(v1);
    v1.insert(v1.end(), h1.bytes.begin(), h1.bytes.end());
    st::WorldIndex parsed_v1;
    JAGE_CHECK(st::WorldIndex::parse(v1, parsed_v1, error) && parsed_v1.version() == 1);
    std::vector<std::uint8_t> v2;
    JAGE_CHECK(st::index_with_packages(v1, std::span<const st::TargetPackages>(&t, 1), v2, error));
    st::WorldIndex parsed_v2;
    JAGE_CHECK(st::WorldIndex::parse(v2, parsed_v2, error) && parsed_v2.version() == 2 && parsed_v2.has_target(st::PackageTarget::Server));
    std::vector<std::uint8_t> bad = v2;
    std::memcpy(bad.data() + 8, &one, 4);
    const jage::core::Sha256 h = jage::core::sha256(std::span<const std::uint8_t>(bad).first(bad.size() - 32));
    std::memcpy(bad.data() + bad.size() - 32, h.bytes.data(), 32);
    st::WorldIndex x;
    JAGE_CHECK(!st::WorldIndex::parse(bad, x, error) && error.find("section 5") != std::string::npos);
    // one entry short for the chunk count
    std::vector<st::TargetPackages> wrong(1);
    wrong[0].chunks.resize(3);
    JAGE_CHECK(!st::index_with_packages(r.bytes, wrong, bad, error));
    (void)p::remove_directory(folder);
}

JAGE_TEST(package, the_static_block_restores_from_its_saved_shapes_as_it_builds_from_its_records) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = small_world("streaming-package-block", report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    std::uint32_t k = 0;
    const std::string key = full_chunk(report, 0, &k);
    std::vector<std::uint8_t> bytes;
    st::PackageStats stats;
    JAGE_CHECK(bake(project, key, bytes, stats));
    st::ServerPackage pkg;
    JAGE_CHECK(st::decode_server_package(bytes, pkg, error));
    jage::physics::PreparedBlock restored, built;
    bool from_saved = false;
    JAGE_CHECK(st::prepare_package_block(pkg, k, restored, from_saved, error) && from_saved);
    // built from the records and the chunk's own heights, which the package leaves to its saved shapes
    std::vector<std::uint8_t> terrain;
    JAGE_CHECK(p::read_file(p::join(scene_dir(project, "world/" + key), "terrain.heights"), terrain) && terrain.size() == 64 + 4u * pkg.header.samples * pkg.header.samples);
    st::ServerPackage records_only = pkg;
    records_only.shapes = {};
    records_only.heights = std::span<const float>(reinterpret_cast<const float*>(terrain.data() + 64), std::size_t{pkg.header.samples} * pkg.header.samples);
    JAGE_CHECK(st::prepare_package_block(records_only, k, built, from_saved, error) && !from_saved);
    JAGE_CHECK(restored.bodies() == built.bodies() && restored.bodies() == 2 && restored.shape_bytes() == built.shape_bytes());
    // both blocks in a world each: the same triangles, and a ray down onto a record names its stable id
    std::vector<jage::physics::Vec3> tri[2];
    std::uint64_t hit_ids[2] = {};
    jage::physics::PreparedBlock* blocks[2] = {&restored, &built};
    const st::StaticRecord& target = pkg.statics.front();
    for (int w = 0; w < 2; ++w) {
        jage::ecs::World world;
        JAGE_CHECK(jage::physics::reserve_static_blocks(world, 4, 1, error));
        JAGE_CHECK(jage::physics::commit_static_blocks(world, std::span<jage::physics::PreparedBlock>(blocks[w], 1), error));
        JAGE_CHECK(jage::physics::static_block_triangles(world, k, tri[w]) && !tri[w].empty());
        jage::physics::Hit hit;
        if (jage::physics::raycast(world, jage::physics::Vec3{static_cast<float>(pkg.statics_head.origin[0] + static_cast<double>(target.matrix[9])), 500.0f, static_cast<float>(pkg.statics_head.origin[2] + static_cast<double>(target.matrix[11]))}, jage::physics::Vec3{0, -1, 0}, 1000.0f, hit)) hit_ids[w] = hit.stable_id;
        JAGE_CHECK(hit.chunk == k);
    }
    JAGE_CHECK(tri[0].size() == tri[1].size() && std::memcmp(tri[0].data(), tri[1].data(), tri[0].size() * sizeof(jage::physics::Vec3)) == 0);
    JAGE_CHECK(hit_ids[0] != 0 && hit_ids[0] == hit_ids[1] && pkg.find(hit_ids[0]) != nullptr);
    // saved shapes of another physics format: the terrain is not in the package, so it is refused naming the bake; with heights it builds
    std::vector<std::uint8_t> other = bytes;
    const std::size_t shapes_at = static_cast<std::size_t>(pkg.shapes.data() - bytes.data());
    other[shapes_at] ^= 1;
    st::ServerPackage older;
    JAGE_CHECK(st::decode_server_package(other, older, error));
    jage::physics::PreparedBlock rebuilt;
    error.clear();
    JAGE_CHECK(!st::prepare_package_block(older, k, rebuilt, from_saved, error) && error.find("bake the package again") != std::string::npos);
    older.heights = records_only.heights;
    JAGE_CHECK(st::prepare_package_block(older, k, rebuilt, from_saved, error) && !from_saved && rebuilt.bodies() == 2);
    // the saved shapes dropped once the block is prepared: the rest of the package, the views moved with it
    std::vector<std::uint8_t> kept = bytes;
    st::ServerPackage dropped;
    JAGE_CHECK(st::decode_server_package(kept, dropped, error));
    st::drop_saved_shapes(kept, dropped);
    JAGE_CHECK(kept.size() == shapes_at && dropped.shapes.empty() && dropped.statics.size() == pkg.statics.size() && std::memcmp(dropped.statics.data(), pkg.statics.data(), pkg.statics.size_bytes()) == 0);
    JAGE_CHECK(reinterpret_cast<const std::uint8_t*>(dropped.stable.data()) >= kept.data() && reinterpret_cast<const std::uint8_t*>(dropped.stable.data()) < kept.data() + kept.size());
    (void)p::remove_directory(folder);
}

// The saved shapes moved over the entity bake, and the entity bake grown over the static block: the decode refuses both, so
// drop_saved_shapes never keeps bytes shorter than a view it rebases.
JAGE_TEST(package, sections_out_of_order_or_overlapping_are_refused) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = small_world("streaming-package-order", report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    std::vector<std::uint8_t> good;
    st::PackageStats stats;
    JAGE_CHECK(bake(project, full_chunk(report, 0), good, stats));
    st::ServerPackage pkg;
    JAGE_CHECK(st::decode_server_package(good, pkg, error) && !pkg.shapes.empty());
    const std::size_t table = sizeof(st::PackageHeader);
    const auto field = [&](std::vector<std::uint8_t>& b, std::size_t section, std::size_t at) { return b.data() + table + section * 16 + at; };
    std::uint32_t entities_at = 0, statics_at = 0;
    std::memcpy(&entities_at, field(good, 0, 8), 4);
    std::memcpy(&statics_at, field(good, 1, 8), 4);
    std::vector<std::uint8_t> before = good;
    const std::uint32_t sixteen = 16;
    std::memcpy(field(before, 5, 8), &entities_at, 4);
    std::memcpy(field(before, 5, 12), &sixteen, 4);
    st::ServerPackage out;
    JAGE_CHECK(!st::decode_server_package(before, out, error) && error.find("section 6 overlaps") != std::string::npos);
    std::vector<std::uint8_t> overlapping = good;
    const std::uint32_t grown = statics_at - entities_at + 16;
    std::memcpy(field(overlapping, 0, 12), &grown, 4);
    JAGE_CHECK(!st::decode_server_package(overlapping, out, error) && error.find("section 2 overlaps") != std::string::npos);
    (void)p::remove_directory(folder);
}

// A server commit holds the entity bake to the header's row count and leaves no row behind when they differ.
JAGE_TEST(package, a_bake_of_other_rows_than_the_header_names_is_refused) {
    sc::WorldReport report;
    const jage::test::TempDir folder_dir = small_world("streaming-package-rows", report);
    const std::string& folder = folder_dir.path();
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    std::vector<std::uint8_t> good;
    st::PackageStats stats;
    JAGE_CHECK(bake(project, full_chunk(report, 0), good, stats));
    st::ServerPackage pkg;
    JAGE_CHECK(st::decode_server_package(good, pkg, error));
    pkg.header.rows += 1;
    e::World world;
    std::vector<e::Entity> rows;
    JAGE_CHECK(!st::commit_server_package(world, pkg, rows, error) && error.find("its header") != std::string::npos && world.entity_count() == 0);
    (void)p::remove_directory(folder);
}

// Version 3: the world's grid, the apron and the holes travel in section 3, and a package's key holds the neighbour rows its apron copies.
JAGE_TEST(package, a_border_row_edit_rebakes_the_neighbour_whose_apron_copies_it_and_an_inside_edit_does_not) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_tmp_3("streaming-package-apron", false);
    const std::string& folder = folder_tmp_3.path();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{20, 20, 20, 20, 61};
    spec.colliders = sc::Distribution{10, 10, 10, 10, 31};
    spec.terrain = 9;
    spec.holes = 4;
    sc::WorldReport report;
    std::string error;
    const bool made = sc::generate_synthetic_world(folder, spec, report, error);
    if (!made) std::printf("generate: %s\n", error.c_str());
    JAGE_CHECK(made);
    if (!made) return;
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    st::PackResult first;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Server, 2, first, error));
    JAGE_CHECK(first.chunks == 4 && first.baked == 4);
    std::vector<std::uint8_t> bytes;
    st::ServerPackage pkg;
    jage::core::Sha256Stream all;
    for (const char* key : {"000_000", "001_000", "000_001", "001_001"}) {
        JAGE_CHECK(p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Server, key), bytes) && st::decode_server_package(bytes, pkg, error));
        all.update(std::span<const std::uint8_t>(bytes));
        JAGE_CHECK(pkg.header.version == st::kPackageVersion && pkg.terrain_head.apron == 2 && pkg.terrain_head.quantum == 1.0 / 1024 && pkg.terrain_head.base == 0);
        JAGE_CHECK(pkg.terrain_head.hole_quads == 24 && pkg.holes.size() == 8 && pkg.heights.empty());
        jage::ecs::World w;
        jage::physics::PreparedBlock block;
        bool restored = false;
        JAGE_CHECK(st::prepare_package_block(pkg, 0, block, restored, error) && restored);
    }
    std::printf("the four packages of the 2 x 2 world: SHA-256 %s\n", all.finish().hex().c_str());
    // the second column from the east of 000_000 is in 001_000's apron, the middle sample in nobody's
    const auto edit = [&](std::uint32_t x, std::uint32_t z) {
        const std::string file = p::join(scene_dir(project, "world/000_000"), "terrain.heights");
        JAGE_CHECK(p::read_file(file, bytes));
        float h;
        std::memcpy(&h, bytes.data() + 64 + (z * 9 + x) * 4, 4);
        h += 1;
        std::memcpy(bytes.data() + 64 + (z * 9 + x) * 4, &h, 4);
        JAGE_CHECK(p::write_file(file, bytes));
    };
    edit(7, 4);
    st::PackResult second;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Server, 2, second, error));
    edit(4, 4);
    st::PackResult third;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Server, 2, third, error));
    std::printf("border row edit: %u baked, %u reused; inside edit: %u baked, %u reused\n", second.baked, second.reused, third.baked, third.reused);
    JAGE_CHECK(second.baked == 2 && second.reused == 2 && third.baked == 1 && third.reused == 3);
    (void)p::remove_directory(folder);
}

// A 6 x 4 hole in 000_000 rebakes it and 001_000, whose apron holds the hole's inside samples; a hole one quad wide has none, so
// moving it rebakes its own chunk alone.
JAGE_TEST(package, a_hole_rebakes_its_chunk_and_the_neighbours_whose_apron_holds_its_no_collision_samples) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_tmp_4("streaming-package-hole-key", false);
    const std::string& folder = folder_tmp_4.path();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{20, 20, 20, 20, 61};
    spec.colliders = sc::Distribution{10, 10, 10, 10, 31};
    spec.terrain = 9;
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(folder, spec, report, error));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    const std::string file = p::join(scene_dir(project, "world/000_000"), std::string(sc::kHolesFile));
    const auto cut = [&](std::uint32_t x0, std::uint32_t x1, std::uint32_t z0, std::uint32_t z1) {
        std::vector<std::uint8_t> quads(64, 0);
        for (std::uint32_t z = z0; z <= z1; ++z)
            for (std::uint32_t x = x0; x <= x1; ++x) quads[z * 8 + x] = 1;
        JAGE_CHECK(p::write_file(file, sc::holes_bytes(8, quads)));
    };
    std::uint32_t baked[4] = {}, reused[4] = {};
    for (int round = 0; round < 4; ++round) {
        if (round == 1) cut(1, 6, 2, 5);
        if (round == 2) cut(1, 6, 4, 4);
        if (round == 3) cut(1, 6, 3, 3);
        st::PackResult r;
        JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Server, 2, r, error));
        baked[round] = r.baked;
        reused[round] = r.reused;
    }
    std::printf("no hole: %u baked; a 6 x 4 hole: %u baked, %u reused; one quad wide: %u baked, %u reused; moved one row: %u baked, %u reused\n", baked[0], baked[1], reused[1], baked[2], reused[2], baked[3], reused[3]);
    JAGE_CHECK(baked[0] == 4 && baked[1] == 2 && reused[1] == 2 && baked[2] == 2 && reused[2] == 2 && baked[3] == 1 && reused[3] == 3);
    (void)p::remove_directory(folder);
}

// pack, the soak's memory world, jage build and jage streaming package make a unit's slot and key in one place (unit_slot,
// unit_package_key): the memory world's terrain packages are the pack's, and a changed terrain grid rebakes every chunk
JAGE_TEST(package, every_bake_path_codes_terrain_on_the_world_grid_with_its_apron_and_the_grid_is_in_the_key) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_tmp_5("streaming-package-paths", false);
    const std::string& folder = folder_tmp_5.path();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{20, 20, 20, 20, 61};
    spec.colliders = sc::Distribution{10, 10, 10, 10, 31};
    spec.terrain = 9;
    spec.holes = 4;
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(folder, spec, report, error));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    st::PackResult first;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Server, 2, first, error) && first.baked == 4);
    st::MemoryWorld memory;
    JAGE_CHECK(st::bake_memory_world(project, "world", memory, error));
    std::uint32_t equal = 0;
    st::ServerPackage pkg;
    for (std::uint32_t k = 0; k < memory.packages.size(); ++k) {
        std::vector<std::uint8_t> packed;
        if (memory.packages[k].empty() || !p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Server, memory.parsed.unit_name(k)), packed)) continue;
        equal += packed == memory.packages[k] ? 1u : 0u;
        JAGE_CHECK(st::decode_server_package(memory.packages[k], pkg, error) && pkg.terrain_head.apron == 2);
    }
    JAGE_CHECK(equal == 4);
    // a hole bit the head does not count is refused
    JAGE_CHECK(st::decode_server_package(memory.packages[0], pkg, error) && !pkg.holes.empty());
    std::vector<std::uint8_t> bad = memory.packages[0];
    const std::size_t at = static_cast<std::size_t>(pkg.holes.data() - memory.packages[0].data());
    bad[at] = static_cast<std::uint8_t>(bad[at] ^ 1u);
    JAGE_CHECK(!st::decode_server_package(bad, pkg, error) && error.find("hole bits") != std::string::npos);
    // another quantum codes every tile differently: no package is reused
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(scene_dir(project, "world"), issues));
    sc::WorldTerrain t = doc.terrain();
    t.quantum = 1.0 / 512.0;
    doc.set_terrain(t);
    JAGE_CHECK(doc.save(scene_dir(project, "world"), issues));
    st::PackResult second;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Server, 2, second, error));
    std::printf("after the quantum changed: %u baked, %u reused\n", second.baked, second.reused);
    JAGE_CHECK(second.baked == 4 && second.reused == 0);
    (void)p::remove_directory(folder);
}

// A hole ending at a chunk's east border: the east neighbour's package carries the ring of its neighbours' cut quads (version 4),
// and the block desc made from that package hands them to physics, whose rim cast reads them at the border.
JAGE_TEST(package, a_neighbours_hole_at_the_border_travels_in_the_package_to_the_block_desc) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_tmp_6("streaming-package-apron-holes", false);
    const std::string& folder = folder_tmp_6.path();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{20, 20, 20, 20, 61};
    spec.colliders = sc::Distribution{10, 10, 10, 10, 31};
    spec.terrain = 9;
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(folder, spec, report, error));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    std::vector<std::uint8_t> quads(64, 0);
    for (std::uint32_t x = 2; x <= 7; ++x) quads[3 * 8 + x] = 1;
    JAGE_CHECK(p::write_file(p::join(scene_dir(project, "world/000_000"), std::string(sc::kHolesFile)), sc::holes_bytes(8, quads)));
    st::PackResult r;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Server, 2, r, error));
    std::vector<std::uint8_t> west, east;
    JAGE_CHECK(p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Server, "000_000"), west) &&
               p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Server, "001_000"), east));
    st::ServerPackage w, e;
    JAGE_CHECK(st::decode_server_package(west, w, error) && st::decode_server_package(east, e, error) && !w.holes.empty());
    std::span<const std::uint8_t> around[9];
    around[3] = w.holes;
    std::vector<std::uint8_t> ring;
    jage::physics::terrain_apron_holes(9, around, ring);
    JAGE_CHECK(!ring.empty() && e.apron_holes.size() == ring.size() && std::equal(ring.begin(), ring.end(), e.apron_holes.begin()));
    std::vector<jage::physics::StaticRecord> records;
    jage::physics::StaticBlockDesc desc;
    st::static_block_desc(e, 1, records, desc);
    JAGE_CHECK(desc.terrain.apron_holes.size() == ring.size());
    jage::physics::PreparedBlock block;
    bool restored = false;
    JAGE_CHECK(st::prepare_package_block(e, 1, block, restored, error) && restored);
    (void)p::remove_directory(folder);
}

JAGE_TEST(package, statics_and_terrain_16_and_100_km_out_keep_their_block_relative_precision) {
    // 100 000.1 is no f32: the block's bodies sit at f32(origin), 1.56 mm from it
    for (const double origin : {16384.0, 100000.0, 100000.1}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(bake_far_chunk(origin, "streaming-package-far", bytes));
        st::ServerPackage pkg;
        std::string error;
        JAGE_CHECK(st::decode_server_package(bytes, pkg, error) && pkg.statics.size() == 2 && pkg.header.samples == 17);
        std::vector<jage::physics::StaticRecord> records;
        jage::physics::StaticBlockDesc desc;
        st::static_block_desc(pkg, 0, records, desc);
        // placed: the body's origin plus the offset against the document's position, since version 5
        const bool relative = pkg.header.version >= 5;
        const double base[3] = {relative ? static_cast<double>(desc.origin.x) : 0.0, 0.0, relative ? static_cast<double>(desc.origin.z) : 0.0};
        double stored = 0;
        for (std::size_t i = 0; i < 2; ++i) stored = std::max(stored, std::fabs(base[0] + static_cast<double>(pkg.statics[i].matrix[9]) - (origin + (i == 0 ? kBoxA : kBoxB))));
        const double corner = std::max(std::fabs(base[0] + static_cast<double>(desc.terrain.origin.x) - (origin + kCorner)), std::fabs(base[2] + static_cast<double>(desc.terrain.origin.z) - (origin + kCorner)));
        // the rounding itself, the same bits on every compiler: one double subtraction of the f32 origin, one cast
        const double body = static_cast<double>(static_cast<float>(origin));
        JAGE_CHECK(pkg.statics[0].matrix[9] == static_cast<float>((origin + kBoxA) - body) && pkg.statics[1].matrix[9] == static_cast<float>((origin + kBoxB) - body));
        JAGE_CHECK(desc.terrain.origin.x == static_cast<float>((origin + kCorner) - body) && desc.terrain.origin.z == static_cast<float>((origin + kCorner) - body));
        // hit: rays along +x onto both boxes' faces and onto the terrain's step, whose body has no centre-of-mass offset
        jage::physics::PreparedBlock block;
        bool restored = false;
        JAGE_CHECK(st::prepare_package_block(pkg, 0, block, restored, error) && restored);
        jage::ecs::World world;
        JAGE_CHECK(commit_one(world, block, error));
        double face[2] = {-1, -1};
        for (const jage::physics::Hit& h : jage::physics::raycast_all(world, {static_cast<float>(origin + 90.0), 2.0f, static_cast<float>(origin + 50.0)}, {1, 0, 0}, 30.0f))
            if (h.stable_id == kFarA || h.stable_id == kFarB) face[h.stable_id == kFarB ? 1 : 0] = static_cast<double>(h.distance);
        JAGE_CHECK(face[0] > 0 && face[1] > 0);
        const double apart = std::fabs(face[1] - face[0] - (kBoxB - kBoxA));
        jage::physics::Hit step;
        const float x0 = static_cast<float>(origin + 10.0);
        JAGE_CHECK(jage::physics::raycast(world, {x0, 2.0f, static_cast<float>(origin + 12.0)}, {1, 0, 0}, 30.0f, step) && step.stable_id == kFarTerrain);
        const double terrain = std::fabs(static_cast<double>(step.distance) - (origin + kCorner + 17.0 - static_cast<double>(x0)));
        std::printf("  %.1f m out, package version %u: placed %.1f um, corner %.1f um, faces apart %.1f um, terrain step %.1f um\n", origin, pkg.header.version, stored * 1e6, corner * 1e6, apart * 1e6, terrain * 1e6);
        JAGE_CHECK(stored < 10e-6 && corner < 10e-6 && apart < 30e-6 && terrain < 30e-6);
    }
}

JAGE_TEST(package, a_version_4_package_with_world_translations_loads_the_same_block_as_before) {
    const double origin = 16384.0;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(bake_far_chunk(origin, "streaming-package-v4", bytes));
    st::ServerPackage pkg;
    std::string error;
    JAGE_CHECK(st::decode_server_package(bytes, pkg, error) && !pkg.shapes.empty() && pkg.heights.empty());
    // the version 4 bytes: f32 world translations; a version 4 package keeps its saved shapes and no heights, as this one
    std::vector<std::uint8_t> v4 = as_version_4(bytes);
    const std::size_t at = static_cast<std::size_t>(reinterpret_cast<const std::uint8_t*>(pkg.statics.data()) - bytes.data());
    float world[2][3];
    for (std::size_t i = 0; i < 2; ++i) {
        const float w[3] = {static_cast<float>(origin + (i == 0 ? kBoxA : kBoxB)), 2.0f, static_cast<float>(origin + 50.0)};
        std::memcpy(world[i], w, sizeof w);
        std::memcpy(v4.data() + at + i * sizeof(st::StaticRecord) + 16 + 9 * 4, w, sizeof w);
    }
    st::ServerPackage old;
    JAGE_CHECK(st::decode_server_package(v4, old, error) && old.header.version == 4 && !old.shapes.empty());
    // what the version 4 reader handed physics: f32 world translations and corner, the f32 origin
    std::vector<jage::physics::StaticRecord> records(old.statics.size());
    for (std::size_t i = 0; i < records.size(); ++i) {
        const st::StaticRecord& r = old.statics[i];
        jage::physics::StaticRecord& o = records[i];
        o.stable_id = r.stable;
        o.shape = static_cast<jage::physics::ShapeKind>(r.shape);
        o.size = {r.size[0], r.size[1], r.size[2]};
        o.center = {r.center[0], r.center[1], r.center[2]};
        o.rotation = {r.rotation[0], r.rotation[1], r.rotation[2], r.rotation[3]};
        o.mesh = r.mesh;
        o.friction = r.friction;
        o.restitution = r.restitution;
        o.layer = r.layer;
        o.collides_with = r.collides_with;
        std::memcpy(o.matrix, r.matrix, sizeof o.matrix);
    }
    jage::physics::StaticBlockDesc expected_desc;
    expected_desc.origin = {static_cast<float>(origin), 0.0f, static_cast<float>(origin)};
    expected_desc.records = records;
    const sc::HeightsHead& t = old.heights_head;
    std::vector<jage::physics::StaticRecord> read;
    jage::physics::StaticBlockDesc desc;
    st::static_block_desc(old, 0, read, desc);
    JAGE_CHECK(!desc.relative && desc.origin.x == expected_desc.origin.x && desc.origin.z == expected_desc.origin.z && read.size() == 2);
    for (std::size_t i = 0; i < 2; ++i) JAGE_CHECK(std::memcmp(read[i].matrix + 9, world[i], sizeof world[i]) == 0 && st::record_world_position(old, old.statics[i]).x == static_cast<double>(world[i][0]));
    JAGE_CHECK(desc.terrain.origin.x == static_cast<float>(t.corner[0]) && desc.terrain.origin.y == static_cast<float>(t.corner[1]) && desc.terrain.origin.z == static_cast<float>(t.corner[2]));
    // restored from its saved shapes as every version 4 package is: the same block as the version 5 package's
    jage::physics::PreparedBlock loaded, loaded_v5;
    bool restored = false, restored_v5 = false;
    JAGE_CHECK(st::prepare_package_block(old, 0, loaded, restored, error) && restored);
    JAGE_CHECK(st::prepare_package_block(pkg, 0, loaded_v5, restored_v5, error) && restored_v5);
    std::vector<std::uint8_t> saved_loaded, saved_loaded_v5;
    JAGE_CHECK(jage::physics::save_static_block(loaded, saved_loaded, error) && jage::physics::save_static_block(loaded_v5, saved_loaded_v5, error) && !saved_loaded.empty() && saved_loaded == saved_loaded_v5);
    std::vector<jage::physics::Vec3> restored_tri[2];
    jage::physics::PreparedBlock* restored_blocks[2] = {&loaded, &loaded_v5};
    for (int w = 0; w < 2; ++w) {
        jage::ecs::World world_of;
        JAGE_CHECK(commit_one(world_of, *restored_blocks[w], error) && jage::physics::static_block_triangles(world_of, 0, restored_tri[w]) && !restored_tri[w].empty());
    }
    JAGE_CHECK(restored_tri[0].size() == restored_tri[1].size() && std::memcmp(restored_tri[0].data(), restored_tri[1].data(), restored_tri[0].size() * sizeof(jage::physics::Vec3)) == 0);
    // the records alone, built as the version 4 reader built them: the same block, bit for bit (the heights left the package)
    desc.terrain = {};
    jage::physics::PreparedBlock built, expected;
    std::vector<std::uint8_t> saved, saved_expected;
    JAGE_CHECK(jage::physics::prepare_static_block(desc, built, error) && jage::physics::save_static_block(built, saved, error));
    JAGE_CHECK(jage::physics::prepare_static_block(expected_desc, expected, error) && jage::physics::save_static_block(expected, saved_expected, error) && saved == saved_expected);
    std::vector<jage::physics::Vec3> tri[2];
    jage::physics::PreparedBlock* blocks[2] = {&built, &expected};
    for (int w = 0; w < 2; ++w) {
        jage::ecs::World world_of;
        JAGE_CHECK(commit_one(world_of, *blocks[w], error) && jage::physics::static_block_triangles(world_of, 0, tri[w]) && !tri[w].empty());
    }
    JAGE_CHECK(tri[0].size() == tri[1].size() && std::memcmp(tri[0].data(), tri[1].data(), tri[0].size() * sizeof(jage::physics::Vec3)) == 0);
    // Jolt is built cross-platform deterministic: layout 5 keeps the payload bytes [16..) of layout 4, whose static Box and Convex leaves have radius 0
    const std::string sha = jage::core::sha256(saved).hex();
    std::vector<std::uint8_t> as_v2 = saved;
    const std::uint64_t v2_format = (jage::physics::static_block_format() & 0x0000FFFFFFFFFFFFull) | (std::uint64_t{2} << 48);
    std::memcpy(as_v2.data(), &v2_format, 8);
    const std::string sha_v2 = jage::core::sha256(as_v2).hex();
    std::printf("  version 4 records' block: %zu saved bytes, SHA-256 %s (v2 header %s)\n", saved.size(), sha.c_str(), sha_v2.c_str());
    JAGE_CHECK(saved.size() == 295 && sha == "7c671663ce766c082c80477b81d3cceea54c404074ee3bbcef856bef25e96b19" && sha_v2 == "a7a721566036081e54400c32d166c8c849f73ea61543b4aa5fef777f1b92d9af");
}

JAGE_TEST(package, record_world_position_puts_a_promoted_record_where_its_document_put_it) {
    const double origin = 100000.1;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(bake_far_chunk(origin, "streaming-package-world", bytes));
    st::ServerPackage pkg;
    std::string error;
    JAGE_CHECK(st::decode_server_package(bytes, pkg, error) && pkg.header.version == st::kPackageVersion);
    for (std::size_t i = 0; i < 2; ++i) {
        const jage::core::Vec3d w = st::record_world_position(pkg, pkg.statics[i]);
        JAGE_CHECK(std::fabs(w.x - (origin + (i == 0 ? kBoxA : kBoxB))) < 10e-6 && std::fabs(w.y - 2.0) < 1e-6 && std::fabs(w.z - (origin + 50.0)) < 10e-6);
    }
    // version 4 holds the f32 world translation itself
    std::vector<std::uint8_t> v4 = as_version_4(bytes);
    const float world = static_cast<float>(origin + kBoxA);
    std::memcpy(v4.data() + static_cast<std::size_t>(reinterpret_cast<const std::uint8_t*>(pkg.statics.data()) - bytes.data()) + 16 + 9 * 4, &world, 4);
    st::ServerPackage old;
    JAGE_CHECK(st::decode_server_package(v4, old, error));
    JAGE_CHECK(st::record_world_position(old, old.statics[0]).x == static_cast<double>(world));
}

// TRS cases a (negative-scale Box), b (sheared Capsule) and c (sheared Box): pin sp.statics, saved payloads, and cp.entities directly against f11d8c256 byte hashes.
JAGE_TEST(package, trs_cases_b_and_c_match_f11d8c256_bytes) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    const jage::schema::Type* collider = jage::schema::find_type("Collider");
    const jage::schema::Type* transform = jage::schema::find_type("Transform");
    JAGE_CHECK(collider != nullptr && transform != nullptr);
    if (collider == nullptr || transform == nullptr) return;
    const jage::test::TempDir tmp("streaming-trs-bc-pins", false);
    const std::string dir = tmp.path();
    sc::WorldGrid g;
    g.cell = 64; g.count_x = g.count_z = 2;
    st::ChunkSlot slot;
    slot.grid = &g; slot.x = 0; slot.z = 0; slot.chunk = 0;
    namespace j = jage::core::json;
    auto make_case_a = [&]() {
        sc::Document d;
        d.set_name("world/c_0_0");
        sc::Entity& e = d.create("NegBox", {}, {}, 0x2001ull);
        j::Value t = jage::schema::to_json(*transform, transform->defaults);
        t.set("position", j::Value(j::Array{j::Value(12.0), j::Value(1.0), j::Value(12.0)}));
        t.set("scale", j::Value(j::Array{j::Value(-1.0), j::Value(1.0), j::Value(1.0)}));
        e.components["Transform"] = std::move(t);
        e.components["StreamingTestClientOnly"] = j::Value(j::Object{{"glow", j::Value(1.0)}});
        j::Value cv = jage::schema::to_json(*collider, collider->defaults);
        cv.set("shape", j::Value("Box"));
        e.components["Collider"] = std::move(cv);
        return d;
    };
    auto make_doc = [&](const char* shape) {
        sc::Document d;
        d.set_name("world/c_0_0");
        sc::Entity& par = d.create("Par", {}, {}, 0x2001ull);
        j::Value tp = jage::schema::to_json(*transform, transform->defaults);
        tp.set("position", j::Value(j::Array{j::Value(12.0), j::Value(1.0), j::Value(12.0)}));
        tp.set("scale", j::Value(j::Array{j::Value(2.0), j::Value(1.0), j::Value(1.0)}));
        par.components["Transform"] = std::move(tp);
        sc::Entity& ch = d.create("Ch", par.id, {}, 0x2002ull);
        j::Value tc = jage::schema::to_json(*transform, transform->defaults);
        tc.set("rotation", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.38268343), j::Value(0.92387953)}));
        ch.components["Transform"] = std::move(tc);
        ch.components["StreamingTestClientOnly"] = j::Value(j::Object{{"glow", j::Value(1.0)}});
        j::Value cv = jage::schema::to_json(*collider, collider->defaults);
        cv.set("shape", j::Value(shape));
        ch.components["Collider"] = std::move(cv);
        return d;
    };
    // TRS case a (negative-scale Box): server statics, saved payload [16..), and client entities match f11d8c256 bit for bit
    {
        sc::Document ds = make_case_a(), dc = make_case_a();
        std::vector<std::uint8_t> sbytes, cbytes;
        st::PackageStats sstats;
        st::ClientStats cstats;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(st::bake_server_package(ds, dir, slot, sbytes, sstats, issues) && issues.empty());
        st::ServerPackage sp;
        std::string err;
        JAGE_CHECK(st::decode_server_package(sbytes, sp, err) && sp.shapes.size() > 16 && sp.statics.size() == 1);
        const std::span<const std::uint8_t> rec_bytes(reinterpret_cast<const std::uint8_t*>(sp.statics.data()), sp.statics.size_bytes());
        JAGE_CHECK(rec_bytes.size() == 128 && jage::core::sha256(rec_bytes).hex() == "b36ca98143d7b4193f6eeb04f7ce07080bb3c667c244c898491654530a238064");
        const std::span<const std::uint8_t> payload = sp.shapes.subspan(16);
        JAGE_CHECK(payload.size() == 94 && jage::core::sha256(payload).hex() == "a2ff71ee9d00ada6b1b130818acc5cfd172cddd4171b673fc9b1982f9193bf63");
        JAGE_CHECK(st::bake_client_package(dc, dir, slot, cbytes, cstats, issues) && issues.empty());
        st::ClientPackage cp;
        JAGE_CHECK(st::decode_client_package(cbytes, cp, err));
        JAGE_CHECK(cp.entities.size() == 17136 && jage::core::sha256(cp.entities).hex() == "d1f81600f87ba56edc2eb755bc4ad960d45b8233fca5cd3075dc3af02afc5328");
    }
    // TRS case b (Capsule): server statics, saved payload [16..), and client entities match f11d8c256 bit for bit
    {
        sc::Document ds = make_doc("Capsule"), dc1 = make_doc("Capsule");
        std::vector<std::uint8_t> sbytes, cbytes1;
        st::PackageStats sstats;
        st::ClientStats cstats;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(st::bake_server_package(ds, dir, slot, sbytes, sstats, issues) && issues.empty());
        st::ServerPackage sp;
        std::string err;
        JAGE_CHECK(st::decode_server_package(sbytes, sp, err) && sp.shapes.size() > 16 && sp.statics.size() == 1);
        const std::span<const std::uint8_t> rec_bytes(reinterpret_cast<const std::uint8_t*>(sp.statics.data()), sp.statics.size_bytes());
        JAGE_CHECK(rec_bytes.size() == 128 && jage::core::sha256(rec_bytes).hex() == "62ef6c545357396cd4b98dfa5f4f6abfa43d623a8d9505b575cd4234ff5bd214");
        const std::span<const std::uint8_t> payload = sp.shapes.subspan(16);
        JAGE_CHECK(payload.size() == 82 && jage::core::sha256(payload).hex() == "c58a0e37ff46a8378ff317240f53916390f078835002f34c4481a433dee26253");
        JAGE_CHECK(st::bake_client_package(dc1, dir, slot, cbytes1, cstats, issues) && issues.empty());
        st::ClientPackage cp1;
        JAGE_CHECK(st::decode_client_package(cbytes1, cp1, err));
        JAGE_CHECK(cp1.entities.size() == 33904 && jage::core::sha256(cp1.entities).hex() == "8236bc204f83ebf4b36d7e811798a6fa2d66ade3bdd98cec4d59691a1307f1f2");
    }
    // TRS case c (Box): server statics and client entities match f11d8c256 bit for bit; saved shape upgrades from 94-byte decompose_rt BoxShape to exact sheared hull
    {
        sc::Document ds = make_doc("Box"), dc = make_doc("Box");
        std::vector<std::uint8_t> sbytes, cbytes;
        st::PackageStats sstats;
        st::ClientStats cstats;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(st::bake_server_package(ds, dir, slot, sbytes, sstats, issues) && issues.empty());
        st::ServerPackage sp;
        std::string err;
        JAGE_CHECK(st::decode_server_package(sbytes, sp, err) && sp.shapes.size() > 16 && sp.statics.size() == 1);
        const std::span<const std::uint8_t> rec_bytes(reinterpret_cast<const std::uint8_t*>(sp.statics.data()), sp.statics.size_bytes());
        JAGE_CHECK(rec_bytes.size() == 128 && jage::core::sha256(rec_bytes).hex() == "6e81affeca3c48974ce0a401b47d68f49f66d6707fd8604104e9a9a75f2f37de");
        const float* m = sp.statics[0].matrix;
        // scale(2,1,1) * rotZ(45deg) => col0=(sqrt(2), sqrt(2)/2, 0), col1=(-sqrt(2), sqrt(2)/2, 0)
        JAGE_CHECK(std::fabs(m[0] - 1.4142135f) < 1e-4f && std::fabs(m[1] - 0.7071068f) < 1e-4f && std::fabs(m[3] + 1.4142135f) < 1e-4f && std::fabs(m[4] - 0.7071068f) < 1e-4f);
        const std::span<const std::uint8_t> payload = sp.shapes.subspan(16);
        JAGE_CHECK(jage::core::sha256(payload).hex() != "87010b25432213ac0b3a03c237271a67c7823ccfc27841fab7b4bf4eeffb5b8e");
        JAGE_CHECK(st::bake_client_package(dc, dir, slot, cbytes, cstats, issues) && issues.empty());
        st::ClientPackage cp;
        JAGE_CHECK(st::decode_client_package(cbytes, cp, err));
        JAGE_CHECK(cp.entities.size() == 33904 && jage::core::sha256(cp.entities).hex() == "8236bc204f83ebf4b36d7e811798a6fa2d66ade3bdd98cec4d59691a1307f1f2");
    }
}

// Version 7 (manual 41): a record carries its collider's material id beside the values the bake resolved from it, and the block
// and the entity a residency promotes it to step with them.
JAGE_TEST(package, a_record_carries_its_material_and_the_values_the_bake_resolved_at_version_7) {
    sc::WorldReport report;
    const jage::test::TempDir folder = small_world("streaming-package-materials", report);
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder.path(), error));
    const std::string key = full_chunk(report, 0);
    sc::Document chunk;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(project.load_document("world/" + key, chunk, issues, error));
    constexpr std::uint64_t kMaterial = 0x5e1ea5e000317700ull;
    jage::physics::MaterialValues v;
    v.friction = 0.125f;
    v.restitution = 0.75f;
    jage::physics::bind_material(kMaterial, v);
    std::uint64_t stable = 0;
    for (const sc::LocalId id : chunk.all()) {
        sc::Entity* ent = chunk.find(id);
        const auto c = ent->components.find("Collider");
        if (c == ent->components.end() || ent->components.contains("RigidBody") || stable != 0) continue;
        c->second.set("material", j::Value(std::string("5e1ea5e000317700")));
        stable = ent->stable;
    }
    JAGE_CHECK(stable != 0 && chunk.save(issues));
    std::vector<std::uint8_t> out;
    st::PackageStats stats;
    JAGE_CHECK(bake(project, key, out, stats));
    st::ServerPackage pkg;
    JAGE_CHECK(st::decode_server_package(out, pkg, error) && pkg.header.version == st::kPackageVersion);
    const st::StableEntry* entry = pkg.find(stable);
    JAGE_CHECK(entry != nullptr && entry->kind == static_cast<std::uint32_t>(st::StableKind::Static));
    if (entry == nullptr) return;
    const st::StaticRecord& r = pkg.statics[entry->index];
    JAGE_CHECK(r.material_id() == kMaterial && r.friction == 0.125f && r.restitution == 0.75f);
    std::size_t others = 0;
    for (const st::StaticRecord& o : pkg.statics) others += &o != &r && o.material_id() == 0 && o.friction == 0.5f ? 1u : 0u;
    JAGE_CHECK(others + 1 == pkg.statics.size());
    std::vector<jage::physics::StaticRecord> records;
    jage::physics::StaticBlockDesc desc;
    st::static_block_desc(pkg, 0, records, desc);
    JAGE_CHECK(records[entry->index].material == kMaterial && records[entry->index].friction == 0.125f);
}

namespace {
// One chunk with a tile layer: a floor of sixteen cells and a crate from a template of the same chunk, its collider below a plain pivot.
void tile_chunk(sc::Document& d) {
    d.set_name("world/tiles");
    const auto place = [](sc::Entity& en) { en.components["Transform"] = defaults_of("Transform"); };
    sc::Entity& crate = d.create("Crate", {}, {}, 0x3001ull);
    place(crate);
    crate.components["Enabled"] = j::Value(j::Object{{"value", j::Value(false)}});
    sc::Entity& pivot = d.create("Pivot", crate.id, {}, 0x3002ull);
    place(pivot);
    sc::Entity& box = d.create("Box", pivot.id, {}, 0x3003ull);
    place(box);
    const jage::physics::Collider shape = jage::physics::collider_2d(jage::physics::Shape2D::Box, {1, 1});
    box.components["Collider"] = jage::schema::to_json(*jage::schema::find_type("Collider"), &shape);
    for (sc::Entity* part : {&crate, &pivot, &box}) part->components["PrefabTemplate"] = defaults_of("PrefabTemplate");
    sc::Entity& layer = d.create("Layer", {}, {}, 0x3004ull);
    layer.components["TileLayer2D"] = defaults_of("TileLayer2D");
    const auto rule = [&](const char* symbol, std::uint64_t stable) -> j::Value& {
        sc::Entity& r = d.create(symbol, layer.id, {}, stable);
        j::Value& v = r.components["TileRule2D"] = defaults_of("TileRule2D");
        v.set("symbol", j::Value(symbol));
        return v;
    };
    rule("x", 0x3005ull).set("solid", j::Value(true));
    rule("p", 0x3006ull).set("prefab", j::Value(crate.id.str()));
    sc::Entity& page = d.create("Page", layer.id, {}, 0x3007ull);
    j::Value& cells = page.components["TileChunk2D"] = defaults_of("TileChunk2D");
    cells.set("cells", j::Value(std::string(16, 'x') + std::string(10, '.') + "p" + std::string(229, '.')));
}

// The layer of a committed package walked over by a planar character: where each step left it.
std::vector<jage::schema::Vec3> walk_tiles(e::World& world) {
    namespace ph = jage::physics;
    std::vector<jage::schema::Vec3> path;
    ph::TileStats stats;
    std::string error;
    JAGE_CHECK(ph::stream_tiles(world, stats, error) && stats.resident == 1 && stats.boxes == 1 && stats.instances == 1 && stats.sprites == 0);
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    ph::sync(world);
    ph::Hit floor, crate;
    JAGE_CHECK(ph::raycast_2d(world, {4.5f, 5}, {0, -1}, 8, floor) && std::fabs(floor.distance - 4) < 0.001f);
    JAGE_CHECK(ph::raycast_2d(world, {10.5f, 5}, {0, -1}, 8, crate) && std::fabs(crate.distance - 3) < 0.001f);
    const auto hero = world.create<sc::Transform, ph::CharacterMotor, ph::Body2D>();
    world.get<sc::Transform>(hero)->position = {2, 1.05f, 0};
    for (int i = 0; i < 240; ++i) {
        ph::MotorInput input;
        input.x = 1;
        JAGE_CHECK(ph::motor_step(world, hero, input, 1.0f / 60));
        path.push_back(world.get_read<sc::Transform>(hero)->position);
    }
    ph::release(world);
    return path;
}

// Bug: a server package carried no tile layer, so a dedicated server had no ground under a character a client stood on.
JAGE_TEST(package, a_tile_layer_is_the_same_ground_from_the_server_and_the_client_package) {
    jage::physics::link_physics_components();
    const jage::test::TempDir tmp("streaming-package-tiles", false);
    JAGE_CHECK(p::create_directories(tmp.path()));
    const sc::WorldGrid grid = grid64();
    st::ChunkSlot slot;
    slot.grid = &grid;
    sc::Document for_server, for_client;
    tile_chunk(for_server);
    tile_chunk(for_client);
    std::vector<std::uint8_t> server_bytes, client_bytes;
    st::PackageStats sstats;
    st::ClientStats cstats;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(st::bake_server_package(for_server, tmp.path(), slot, server_bytes, sstats, issues));
    JAGE_CHECK(st::bake_client_package(for_client, tmp.path(), slot, client_bytes, cstats, issues) && issues.empty());
    for (const sc::Issue& i : issues) std::printf("    %s\n", i.text().c_str());
    st::ServerPackage server;
    st::ClientPackage client;
    std::string error;
    JAGE_CHECK(st::decode_server_package(server_bytes, server, error) && server.header.statics == 0 && st::decode_client_package(client_bytes, client, error));
    e::World a, b;
    std::vector<e::Entity> rows;
    JAGE_CHECK(st::commit_server_package(a, server, rows, error) && rows.size() == 7);
    JAGE_CHECK(st::commit_client_package(b, client, rows, error) && rows.size() == 7);
    const auto on_server = walk_tiles(a), on_client = walk_tiles(b);
    JAGE_CHECK(on_server.size() == 240 && std::memcmp(on_server.data(), on_client.data(), on_server.size() * sizeof(on_server[0])) == 0);
    // it stands on the floor against the crate
    const jage::schema::Vec3 end = on_server.back();
    std::printf("    stands at %.4f, %.4f\n", static_cast<double>(end.x), static_cast<double>(end.y));
    JAGE_CHECK(end.x > 8 && end.x < 10 && std::fabs(end.y - 1) < 0.05f);
}

}  // namespace
