// Navigation per chunk on streaming (manual 47): the tile derivation, stitching across borders, riding the residency, graph chunks and doors.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "jage/assets/mesh.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/navigation/bake_world.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/spline.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/streaming/soak.hpp"
#include "jage/streaming/paths.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/held_import.hpp"
#include "jage/test/models.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/water.hpp"

namespace nav = jage::navigation;
namespace sc = jage::scene;
namespace st = jage::streaming;
using nav::Vec3;
using jage::core::json::Value;

namespace {

constexpr float kCell = 64;

struct NavWorldFixture {
    std::optional<jage::test::TempDir> owner;
    std::string folder;
    sc::Project project;
};

std::string dir_of(const sc::Project& p, std::string_view name) {
    std::string full, error;
    return p.scene_path(name, "", full, error) ? full : std::string();
}

// a 3 x 3 world of 64 m cells with terrain, a few boxes a chunk and a NavSettings singleton on the world document: the defaults and
// The large-world game's swim depth
bool make_world(const std::string& tag, NavWorldFixture& f, std::uint32_t vegetation = 0, std::uint32_t count = 3) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    nav::link_navigation_components();
    nav::link_navigation_assets();
    f.owner.emplace(tag, false);
    f.folder = f.owner->path();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = count;
    spec.cell = static_cast<std::uint32_t>(kCell);
    spec.entities = count == 2 ? sc::Distribution{4, 4, 4, 4, 13} : sc::Distribution{4, 8, 8, 8, 40};
    spec.colliders = count == 2 ? sc::Distribution{2, 2, 2, 2, 7} : sc::Distribution{2, 4, 4, 4, 20};
    spec.terrain = 9;
    spec.vegetation = vegetation;
    sc::WorldReport report;
    std::string error;
    if (!sc::generate_synthetic_world(f.folder, spec, report, error) || !f.project.open(f.folder, error)) { std::printf("    world: %s\n", error.c_str()); return false; }
    sc::Document world;
    std::vector<sc::Issue> issues;
    const std::string wd = dir_of(f.project, "world");
    if (!world.load(wd, issues)) return false;
    world.singletons()["NavSettings"] = Value(jage::core::json::Object{{"profiles", Value(jage::core::json::Array{Value(jage::core::json::Object{{"max_water_depth", Value(1.155)}})})}});
    return world.save(wd, issues) && f.project.open(f.folder, error);
}

// into a chunk's document, or with an empty chunk into the world document (the always-loaded set)
bool add_object(const NavWorldFixture& f, const std::string& chunk, const std::string& name, Vec3 at, jage::core::json::Object components) {
    sc::Document doc;
    std::vector<sc::Issue> issues;
    const std::string dir = dir_of(f.project, chunk.empty() ? std::string("world") : "world/" + chunk);
    if (!doc.load(dir, issues)) return false;
    sc::Entity& e = doc.create(name, sc::LocalId{}, sc::LocalId{}, 0x5100000000000000ull + std::hash<std::string>{}(name) % 0xffffffull);
    e.components["Transform"] = Value(jage::core::json::Object{{"position", Value(jage::core::json::Array{Value(static_cast<double>(at.x)), Value(static_cast<double>(at.y)), Value(static_cast<double>(at.z))})}});
    for (auto& [type, value] : components) e.components[type] = std::move(value);
    return doc.save(dir, issues);
}
bool add_entity(const NavWorldFixture& f, const std::string& chunk, const std::string& name, Vec3 at, const std::string& type, Value value) {
    return add_object(f, chunk, name, at, {{type, std::move(value)}});
}

// Binds and digests a chunk's meshes as engine/build has every bake of a process do.
struct ChunkMeshes {
    ChunkMeshes() {
        st::set_bake_mesh_binder([](const sc::Project& project, const sc::Document& chunk, std::vector<std::string>& issues) {
            std::set<std::uint64_t> bound;
            return jage::physics::bind_document_meshes(project, chunk, bound, issues);
        });
        st::set_bake_mesh_digester(&jage::physics::mesh_asset_digests);
    }
    ~ChunkMeshes() {
        st::set_bake_mesh_binder(nullptr);
        st::set_bake_mesh_digester(nullptr);
    }
    ChunkMeshes(const ChunkMeshes&) = delete;
    ChunkMeshes& operator=(const ChunkMeshes&) = delete;
};

// A CsgBody that starts as the model `mesh`, with its collider.
jage::core::json::Object model_body(const char* mesh) {
    using jage::core::json::Object;
    return {{"CsgBody", Value(Object{{"source", Value(Object{{"kind", Value("Mesh")}, {"mesh", Value(mesh)}})}})}, {"Collider", Value(Object{{"shape", Value("Csg")}})}};
}

// every resident unit's section 7 in one mesh, in unit order
std::unique_ptr<nav::Mesh> mesh_of(const st::MemoryWorld& w, std::vector<std::vector<std::uint8_t>>& keep) {
    std::unique_ptr<nav::Mesh> m;
    std::string error;
    keep = w.packages;
    for (std::vector<std::uint8_t>& p : keep) {
        if (p.empty()) continue;
        st::ServerPackage view;
        if (!st::decode_server_package(p, view, error) || view.navigation.empty()) continue;
        const std::size_t at = static_cast<std::size_t>(view.navigation.data() - p.data());
        nav::TileSetView ts;
        if (!nav::view_tile_set(std::span<std::uint8_t>(p).subspan(at, view.navigation.size()), ts, error)) { std::printf("    %s\n", error.c_str()); return nullptr; }
        if (m == nullptr) {
            nav::NavSettings s;
            s.profiles.push_back(ts.profiles[0].profile);
            m = nav::Mesh::create(s, 0, 64, error);
        }
        for (const nav::TileView& t : ts.profiles[0].tiles) JAGE_CHECK(m->add_tile(t.mesh_data, error));
    }
    return m;
}

struct Pool {
    explicit Pool(unsigned workers) { jage::jobs::start(workers); }
    ~Pool() { jage::jobs::stop(); }
};

}  // namespace

// Acceptance: a second pack reuses every unit; one moved box bakes its unit and the units that read it, nothing else.
JAGE_TEST(cache, a_second_bake_reuses_every_unit_and_a_moved_box_bakes_its_readers_only) {
    NavWorldFixture f;
    JAGE_CHECK(make_world("navigation-cache", f));
    st::PackResult first, second, third;
    std::string error;
    if (!st::pack_world(f.project, "world", st::PackageTarget::Server, 2, first, error)) std::printf("    pack: %s\n", error.c_str());
    JAGE_CHECK(st::pack_world(f.project, "world", st::PackageTarget::Server, 2, second, error));
    std::printf("    first %u baked, second %u baked %u reused\n", first.baked, second.baked, second.reused);
    JAGE_CHECK(first.baked == first.chunks && second.baked == 0 && second.reused == first.chunks);
    // a box in the corner cell 000_000: its unit and its two neighbours and the diagonal read it
    JAGE_CHECK(add_entity(f, "000_000", "moved box", Vec3{20, 2, 20}, "Collider", Value(jage::core::json::Object{{"shape", Value(std::string("Box"))}})));
    JAGE_CHECK(f.project.open(f.folder, error));
    JAGE_CHECK(st::pack_world(f.project, "world", st::PackageTarget::Server, 2, third, error));
    std::printf("    after the move %u baked %u reused\n", third.baked, third.reused);
    JAGE_CHECK(third.baked == 4 && third.reused == first.chunks - 4);
    // the index names the tiles: section 9
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::read(third.index, index, error));
    JAGE_CHECK(index.version() == st::kIndexVersionNavigation && index.navigation().size() == 1 && index.navigation()[0].tiles >= 36);
}

// Bug: the digest of every prefab was in each unit's tile key, so a changed prefab that no unit holds baked all tiles again.
JAGE_TEST(cache, a_changed_prefab_bakes_the_readers_of_its_holder_only) {
    NavWorldFixture f;
    JAGE_CHECK(make_world("navigation-prefab", f));
    std::string error;
    std::vector<sc::Issue> issues;
    const auto prefab = [&](const char* name, double size) {
        sc::Document doc;
        doc.set_kind(sc::DocumentKind::Prefab);
        sc::Entity& e = doc.create(name, {});
        e.components["Transform"] = Value(jage::core::json::Object{});
        e.components["Collider"] = Value(jage::core::json::Object{{"size", Value(jage::core::json::Array{Value(size), Value(size), Value(size)})}});
        return f.project.save_document(name, doc, issues, error);
    };
    JAGE_CHECK(f.project.add_document("crate", "prefab") && f.project.add_document("creature", "prefab") && f.project.save(error) && prefab("crate", 1) && prefab("creature", 1));
    sc::Document chunk;
    const std::string dir = dir_of(f.project, "world/000_000");
    JAGE_CHECK(chunk.load(dir, issues));
    sc::Entity& placed = chunk.create("crate", {});
    placed.components["Transform"] = Value(jage::core::json::Object{{"position", Value(jage::core::json::Array{Value(20.0), Value(2.0), Value(20.0)})}});
    placed.prefab = std::make_unique<sc::PrefabInstance>();
    placed.prefab->path = "prefabs/crate";
    JAGE_CHECK(chunk.save(dir, issues));
    const auto baked = [&] {
        st::PackResult r;
        if (!st::pack_world(f.project, "world", st::PackageTarget::Server, 2, r, error)) std::printf("    pack: %s\n", error.c_str());
        return r.baked;
    };
    const std::uint32_t first = baked(), again = baked();
    JAGE_CHECK(prefab("creature", 3));
    const std::uint32_t creature = baked();
    JAGE_CHECK(prefab("crate", 3));
    const std::uint32_t crate = baked(), last = baked();
    std::printf("    baked %u, then %u, after the creature %u, after the crate %u, then %u\n", first, again, creature, crate, last);
    JAGE_CHECK(first > 4 && again == 0 && creature == 0 && crate == 4 && last == 0);
}

// Bug: a chunk's tiles were not baked again for a new model of a body in it, whose shape they are to hold.
JAGE_TEST(cache, a_replaced_model_bakes_the_readers_of_the_chunk_whose_body_starts_as_it) {
    const ChunkMeshes meshes;
    NavWorldFixture f;
    JAGE_CHECK(make_world("navigation-body-model", f));
    std::string error;
    JAGE_CHECK(jage::platform::write_text(f.owner->child("assets.manifest.json"), R"({"version":1,"default_licence":"CC0","entries":[{"id":"5e1fc011de000031","path":"rock.obj"}]})"));
    JAGE_CHECK(jage::platform::write_text(f.owner->child("assets/rock.obj"), jage::test::closed_box_obj(4, 2, 4)));
    JAGE_CHECK(add_object(f, "000_000", "rock", Vec3{20, 2, 20}, model_body("5e1fc011de000031")) && f.project.open(f.folder, error));
    const auto baked = [&] {
        st::PackResult r;
        if (!st::pack_world(f.project, "world", st::PackageTarget::Server, 2, r, error)) std::printf("    pack: %s\n", error.c_str());
        return r.baked;
    };
    const std::uint32_t first = baked(), again = baked();
    JAGE_CHECK(jage::platform::write_text(f.owner->child("assets/rock.obj"), jage::test::closed_box_obj(10, 2, 10)));
    {
        // the next scan of the project imports it, an editor's or the build's
        jage::assets::Database db(f.folder);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    const std::uint32_t replaced = baked(), last = baked();
    std::printf("    baked %u, then %u, with the new model %u, then %u\n", first, again, replaced, last);
    JAGE_CHECK(first > 4 && again == 0 && replaced == 4 && last == 0);
}

// Acceptance: a chunk with a tile that cannot be baked ships without it, with one Error that names chunk, tile and cause, and the next
// pack bakes that chunk again.
JAGE_TEST(cache, a_chunk_ships_without_a_tile_that_cannot_be_baked) {
    NavWorldFixture f;
    JAGE_CHECK(make_world("navigation-missing", f));
    for (int i = 0; i < 70; ++i)
        JAGE_CHECK(add_entity(f, "001_001", "floor " + std::to_string(i), Vec3{80, 200 + 2.5f * static_cast<float>(i), 80}, "Collider",
                              Value(jage::core::json::Object{{"shape", Value(std::string("Box"))}, {"size", Value(jage::core::json::Array{Value(6.0), Value(0.2), Value(6.0)})}})));
    std::string error;
    JAGE_CHECK(f.project.open(f.folder, error));
    struct Errors {
        std::vector<std::string> messages;
        jage::core::DiagnosticSink before = nullptr;
        void* before_user = nullptr;
        Errors() {
            before = jage::core::diagnostic_sink(&before_user);
            jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
                if (d.severity == jage::core::Severity::Error) static_cast<Errors*>(user)->messages.emplace_back(d.message);
            }, this);
        }
        ~Errors() { jage::core::set_diagnostic_sink(before, before_user); }
        Errors(const Errors&) = delete;
        Errors& operator=(const Errors&) = delete;
    } errors;
    st::PackResult first, second;
    const bool packed = st::pack_world(f.project, "world", st::PackageTarget::Server, 1, first, error);
    std::printf("    packed %d, %u baked; %zu errors: %s\n", packed, first.baked, errors.messages.size(), errors.messages.empty() ? error.c_str() : errors.messages[0].c_str());
    JAGE_CHECK(packed && first.baked == first.chunks && errors.messages.size() == 1);
    JAGE_CHECK(errors.messages.size() == 1 && errors.messages[0].find("world/001_001") != std::string::npos && errors.messages[0].find("tile 2,2") != std::string::npos && errors.messages[0].find("layers") != std::string::npos);
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::read(first.index, index, error) && index.navigation().size() == 1 && index.navigation()[0].tiles >= 35);
    JAGE_CHECK(st::pack_world(f.project, "world", st::PackageTarget::Server, 1, second, error));
    std::printf("    again: %u baked, %u reused, %zu errors\n", second.baked, second.reused, errors.messages.size());
    JAGE_CHECK(second.baked == 1 && second.reused == first.chunks - 1 && errors.messages.size() == 2);
}

// Bug: in a world with NavSettings one broken object refused the server's world, since the tiles read the neighbours before a chunk's own bake.
JAGE_TEST(cache, a_broken_object_is_left_out_of_the_tiles_and_no_world_is_refused) {
    NavWorldFixture whole, broken;
    JAGE_CHECK(make_world("navigation-whole", whole) && make_world("navigation-broken", broken));
    const auto collider = [](Value size) { return Value(jage::core::json::Object{{"shape", Value("Box")}, {"size", std::move(size)}}); };
    for (const NavWorldFixture* f : {&whole, &broken}) JAGE_CHECK(add_entity(*f, "001_001", "Wall", Vec3{96, 2, 96}, "Collider", collider(Value(jage::core::json::Array{Value(6.0), Value(3.0), Value(6.0)}))));
    // a value that does not read and a reference to nothing
    JAGE_CHECK(add_entity(broken, "001_001", "Crate", Vec3{90, 2, 90}, "Collider", collider(Value("wide"))));
    JAGE_CHECK(add_entity(broken, "001_001", "Lost", Vec3{92, 2, 92}, "Joint", Value(jage::core::json::Object{{"kind", Value("Fixed")}, {"body_a", Value("zzzzzz")}})));
    std::string error;
    st::PackResult clean, first, second;
    JAGE_CHECK(whole.project.open(whole.folder, error) && broken.project.open(broken.folder, error));
    JAGE_CHECK(st::pack_world(whole.project, "world", st::PackageTarget::Server, 2, clean, error));
    const bool packed = st::pack_world(broken.project, "world", st::PackageTarget::Server, 2, first, error);
    std::printf("    packed %d, %u of %u baked%s%s\n", packed, first.baked, first.chunks, packed ? "" : ": ", packed ? "" : error.c_str());
    for (const st::LeftOut& l : first.left_out) std::printf("    %s\n", l.text().c_str());
    JAGE_CHECK(packed && first.baked == first.chunks);
    for (const char* name : {"Crate", "Lost"}) JAGE_CHECK(std::ranges::any_of(first.left_out, [&](const st::LeftOut& l) { return l.entity == name && l.chunk == "001_001" && l.stable != 0; }));
    // the tiles are those of the world without the two, in every chunk that reads theirs
    for (const char* chunk : {"000_000", "001_000", "000_001", "001_001", "002_002"}) {
        std::vector<std::uint8_t> a, b;
        st::ServerPackage va, vb;
        JAGE_CHECK(jage::platform::read_file(st::packed_package_path(whole.project, "world", st::PackageTarget::Server, chunk), a) && st::decode_server_package(a, va, error));
        JAGE_CHECK(jage::platform::read_file(st::packed_package_path(broken.project, "world", st::PackageTarget::Server, chunk), b) && st::decode_server_package(b, vb, error));
        JAGE_CHECK(!va.navigation.empty() && std::ranges::equal(va.navigation, vb.navigation));
    }
    // only the chunk with the two bakes again
    JAGE_CHECK(st::pack_world(broken.project, "world", st::PackageTarget::Server, 2, second, error) && second.baked == 1 && second.left_out.size() == first.left_out.size());
}

// Bug: the cells of a 2 x 2 world read the same neighbours, so they had one key and all got the first cell's tiles.
JAGE_TEST(streamed, cells_that_read_the_same_neighbours_bake_their_own_tiles) {
    NavWorldFixture f;
    st::MemoryWorld world;
    std::string error;
    if (!make_world("navigation-four-cells", f, 0, 2) || !st::bake_memory_world(f.project, "world", world, error)) { std::printf("    bake: %s\n", error.c_str()); JAGE_CHECK(false); return; }
    std::vector<std::vector<std::uint8_t>> sets, keep;
    for (const std::vector<std::uint8_t>& p : world.packages) {
        st::ServerPackage view;
        if (!p.empty() && st::decode_server_package(p, view, error) && !view.navigation.empty()) sets.emplace_back(view.navigation.begin(), view.navigation.end());
    }
    JAGE_CHECK(sets.size() == 4);
    for (std::size_t i = 0; i < sets.size(); ++i)
        for (std::size_t k = 0; k < i; ++k) JAGE_CHECK(sets[i] != sets[k]);
    const std::unique_ptr<nav::Mesh> m = mesh_of(world, keep);
    if (m == nullptr) { JAGE_CHECK(false); return; }
    nav::NavQuery q;
    q.extents = Vec3{2, 50, 2};
    Vec3 corners[64];
    for (const Vec3 to : {Vec3{118, 0, 10}, Vec3{10, 0, 118}, Vec3{118, 0, 118}}) {
        const nav::PathResult path = m->find_path(Vec3{10, 0, 10}, to, q, corners);
        JAGE_CHECK(path.status == nav::NavStatus::Complete && !path.partial);
    }
}

// Acceptance: a path across a chunk border has no gap; a modifier volume and a lake across the border give both sides the same edge.
JAGE_TEST(streamed, a_path_crosses_chunk_borders_and_volumes_and_lakes_cut_both_sides_alike) {
    NavWorldFixture f;
    JAGE_CHECK(make_world("navigation-streamed", f));
    st::MemoryWorld plain;
    std::string error;
    if (!st::bake_memory_world(f.project, "world", plain, error)) std::printf("    bake: %s\n", error.c_str());
    std::vector<std::vector<std::uint8_t>> keep;
    std::unique_ptr<nav::Mesh> m = mesh_of(plain, keep);
    JAGE_CHECK(m != nullptr && m->stats().full_link_pools == 0);
    nav::NavHit a, b;
    nav::NavQuery q;
    q.extents = Vec3{2, 50, 2};
    nav::NavHit under;
    JAGE_CHECK(m->sample(Vec3{60, 0, 40}, q, a) && m->sample(Vec3{68, 0, 40}, q, b) && m->sample(Vec3{64, 0, 48}, q, under));
    nav::NavHit dry, far;
    JAGE_CHECK(m->sample(Vec3{100, 0, 100}, q, dry) && m->sample(Vec3{150, 0, 150}, q, far));
    Vec3 corners[64];
    const nav::PathResult across = m->find_path(Vec3{10, a.point.y, 10}, Vec3{180, b.point.y, 180}, q, corners);
    std::printf("    across three chunks: status %d partial %d, %u corners, %u polygons\n", static_cast<int>(across.status), across.partial, across.corners, across.polygons);
    JAGE_CHECK(across.status == nav::NavStatus::Complete && !across.partial);
    // a volume of area 5 and a lake 8 m over the ground, both centred on the border x = 64 and placed in the left chunk
    JAGE_CHECK(add_entity(f, "000_000", "volume", Vec3{64, a.point.y, 20}, "NavModifierVolume",
                          Value(jage::core::json::Object{{"size", Value(jage::core::json::Array{Value(8.0), Value(40.0), Value(8.0)})}, {"area", Value(static_cast<std::int64_t>(5))}})));
    JAGE_CHECK(add_entity(f, "000_000", "lake", Vec3{64, under.point.y + 7.0f, 48}, "Water",
                          Value(jage::core::json::Object{{"kind", Value(std::string("Lake"))}, {"size", Value(jage::core::json::Array{Value(8.0), Value(2.0), Value(8.0)})}})));
    // a trigger box on the ground is no obstacle; a volume of area 7 in the world document marks the ground it covers
    JAGE_CHECK(add_entity(f, "001_001", "trigger", Vec3{dry.point.x, dry.point.y + 1.0f, dry.point.z}, "Collider",
                          Value(jage::core::json::Object{{"shape", Value(std::string("Box"))}, {"size", Value(jage::core::json::Array{Value(3.0), Value(2.0), Value(3.0)})}, {"trigger", Value(true)}})));
    JAGE_CHECK(add_entity(f, "", "always", far.point, "NavModifierVolume",
                          Value(jage::core::json::Object{{"size", Value(jage::core::json::Array{Value(6.0), Value(40.0), Value(6.0)})}, {"area", Value(static_cast<std::int64_t>(7))}})));
    JAGE_CHECK(f.project.open(f.folder, error));
    st::MemoryWorld cut;
    JAGE_CHECK(st::bake_memory_world(f.project, "world", cut, error));
    m = mesh_of(cut, keep);
    JAGE_CHECK(m != nullptr);
    nav::NavQuery only5 = q;
    only5.areas = 1ull << 5;
    nav::NavHit l, r;
    const bool left5 = m->sample(Vec3{62, a.point.y, 20}, only5, l), right5 = m->sample(Vec3{66, a.point.y, 20}, only5, r);
    nav::NavQuery tight;
    tight.extents = Vec3{0.5f, 50, 0.5f};
    nav::NavHit wl, wr;
    // ground under the probe: a polygon whose nearest point lies within half a metre of it (a box query also finds the lake's shore)
    const auto ground = [&](Vec3 at, nav::NavHit& h) { return m->sample(at, tight, h) && std::fabs(static_cast<double>(h.point.x - at.x)) < 0.5 && std::fabs(static_cast<double>(h.point.z - at.z)) < 0.5; };
    const bool wet_left = ground(Vec3{62, under.point.y, 48}, wl), wet_right = ground(Vec3{66, under.point.y, 48}, wr);
    std::printf("    area 5 left %d right %d; ground under the lake left %d right %d\n", left5, right5, wet_left, wet_right);
    JAGE_CHECK(left5 && right5 && l.polygon.x() == 1 && r.polygon.x() == 2);
    JAGE_CHECK(!wet_left && !wet_right);
    nav::NavHit in_trigger, area7;
    nav::NavQuery only7 = q;
    only7.areas = 1ull << 7;
    const bool trigger_ground = ground(dry.point, in_trigger), marked = m->sample(far.point, only7, area7);
    std::printf("    ground under the trigger %d; area 7 from the world document %d\n", trigger_ground, marked);
    JAGE_CHECK(trigger_ground && std::fabs(in_trigger.point.y - dry.point.y) < 0.5f);
    JAGE_CHECK(marked);
}

// Bug: a chunk's tiles held no result of CSG: a path of a streamed world led through every CsgBody and CsgCombine.
JAGE_TEST(streamed, the_tiles_of_a_chunk_know_its_csg_bodies_and_combines) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    const ChunkMeshes meshes;
    NavWorldFixture f;
    std::string error;
    JAGE_CHECK(make_world("navigation-chunk-csg", f, 0, 2));
    JAGE_CHECK(jage::platform::write_text(f.owner->child("assets.manifest.json"),
        R"({"version":1,"default_licence":"CC0","entries":[{"id":"5e1fc011de000032","path":"slab.obj"},{"id":"5e1fc011de000033","path":"always.obj"}]})"));
    for (const char* file : {"assets/slab.obj", "assets/always.obj"}) JAGE_CHECK(jage::platform::write_text(f.owner->child(file), jage::test::closed_box_obj(6, 1.2, 6)));
    st::MemoryWorld plain, built;
    std::vector<std::vector<std::uint8_t>> keep;
    JAGE_CHECK(f.project.open(f.folder, error) && st::bake_memory_world(f.project, "world", plain, error));
    std::unique_ptr<nav::Mesh> m = mesh_of(plain, keep);
    if (m == nullptr) { JAGE_CHECK(false); return; }
    nav::NavQuery tight;
    tight.extents = Vec3{0.4f, 0.4f, 0.4f};
    const auto ground = [&](Vec3 at) { nav::NavHit h; return m->sample(at, tight, h) && std::hypot(h.point.x - at.x, h.point.z - at.z) < 0.3f && std::fabs(h.point.y - at.y) < 0.5f; };
    // open ground of the plain world
    const auto level = [&](float x0, float z0) {
        nav::NavQuery high = tight;
        high.extents.y = 50;
        for (float z = z0; z < z0 + 40; z += 2)
            for (float x = x0; x < x0 + 40; x += 2) {
                nav::NavHit h;
                if (!m->sample(Vec3{x, 0, z}, high, h)) continue;
                const Vec3 at{x, h.point.y, z};
                bool open = ground(at);
                for (const auto& [dx, dz] : {std::pair{-0.8f, 0.0f}, {0.8f, 0.0f}, {0.0f, -0.8f}, {0.0f, 0.8f}}) open = open && ground(Vec3{x + dx, at.y, z + dz});
                if (open) return at;
            }
        JAGE_CHECK(false);
        return Vec3{};
    };
    const Vec3 slab = level(12, 12), box = level(76, 12), combine = level(12, 76), always = level(76, 76);
    const auto raised = [](Vec3 at) { return Vec3{at.x, at.y + 0.5f, at.z}; };
    const auto sides = [] { return Value(Array{Value(6.0), Value(1.2), Value(6.0)}); };
    const Object solid{{"shape", Value("Csg")}};
    JAGE_CHECK(add_object(f, "000_000", "slab", raised(slab), model_body("5e1fc011de000032")));
    JAGE_CHECK(add_object(f, "001_000", "box", raised(box), {{"CsgBody", Value(Object{{"source", Value(Object{{"kind", Value("Box")}, {"size", sides()}})}})}, {"Collider", Value(solid)}}));
    JAGE_CHECK(add_object(f, "000_001", "combine", raised(combine), {{"CsgCombine", Value(Object{{"collider", Value("Exact")}})}, {"Collider", Value(solid)}}));
    {
        sc::Document chunk;
        std::vector<sc::Issue> issues;
        const std::string folder = dir_of(f.project, "world/000_001");
        JAGE_CHECK(chunk.load(folder, issues));
        sc::Entity& hull = chunk.create("hull", chunk.find_name("combine")->id, sc::LocalId{}, 0x5100000000000777ull);
        hull.components["Transform"] = Value(Object{});
        hull.components["CsgBrush"] = Value(Object{{"size", sides()}});
        JAGE_CHECK(chunk.save(folder, issues));
    }
    JAGE_CHECK(add_object(f, "", "always", raised(always), model_body("5e1fc011de000033")));
    JAGE_CHECK(f.project.open(f.folder, error));
    if (!st::bake_memory_world(f.project, "world", built, error)) std::printf("    bake: %s\n", error.c_str());
    m = mesh_of(built, keep);
    if (m == nullptr) { JAGE_CHECK(false); return; }
    for (const auto& [name, at] : {std::pair{"a body of a model", slab}, {"a body of a box", box}, {"a combine", combine}, {"a body of a model in the always-loaded set", always}}) {
        const bool under = ground(at);
        std::printf("    ground under %s: %d\n", name, under);
        JAGE_CHECK(!under);
    }
}

// Acceptance: tiles ride the residency: a path ends partial at a chunk that is not resident and completes once it is; a deactivation
// removes its tiles; a swap replaces them; a world with a second runtime layer activates both units and only the first bakes tiles.
JAGE_TEST(residency, tiles_enter_and_leave_with_their_chunks) {
    const Pool pool(0);
    NavWorldFixture f;
    JAGE_CHECK(make_world("navigation-residency", f, 2));
    st::MemoryWorld w;
    std::string error;
    JAGE_CHECK(st::bake_memory_world(f.project, "world", w, error));
    const st::WorldIndex& index = w.parsed;
    JAGE_CHECK(index.unit_layers() == 2);
    std::uint32_t layer_tiles = 0;
    for (std::uint32_t k = index.chunk_count(); k < index.unit_count(); ++k) {
        st::ServerPackage view;
        if (!w.packages[k].empty() && st::decode_server_package(w.packages[k], view, error)) layer_tiles += view.navigation.empty() ? 0u : 1u;
    }
    JAGE_CHECK(layer_tiles == 0);
    jage::ecs::World world;
    std::optional<st::Residency> residency;
    residency.emplace();
    st::ResidencyProfile profile;
    profile.lead_ticks = 1;
    JAGE_CHECK(residency->attach(world, index, w.reader(), profile, error));
    sc::TransformSystem transforms;
    const jage::ecs::Entity source = world.create<sc::Transform, st::StreamingSource>();
    world.get<st::StreamingSource>(source)->activate_radius = 0;
    world.get<st::StreamingSource>(source)->load_radius = 0;
    world.get<st::StreamingSource>(source)->linger_s = 0;
    world.get<sc::Transform>(source)->position = Vec3{32, 0, 32};
    std::uint64_t tick = 0;
    const auto step = [&] { (void)transforms.update(world); residency->update(world, tick); residency->commit(world, tick); ++tick; };
    for (int i = 0; i < 20; ++i) step();
    JAGE_CHECK(nav::has_mesh(world));
    const std::uint32_t corner = index.unit_of(0, 0), far = 8;
    JAGE_CHECK(residency->activated(corner));
    const bool far_resident = residency->activated(far);
    nav::NavQuery q;
    q.extents = Vec3{2, 50, 2};
    nav::NavHit start;
    JAGE_CHECK(nav::sample(world, Vec3{20, 0, 20}, q, start));
    Vec3 corners[64];
    const nav::PathResult before = nav::find_path(world, start.point, Vec3{170, start.point.y, 170}, q, corners);
    std::printf("    far chunk resident %d: path status %d partial %d\n", far_resident, static_cast<int>(before.status), before.partial);
    JAGE_CHECK(!far_resident && before.status == nav::NavStatus::Complete && before.partial);
    world.get<sc::Transform>(source)->position = Vec3{160, 0, 160};
    for (int i = 0; i < 40; ++i) step();
    JAGE_CHECK(residency->activated(far));
    nav::NavHit goal;
    JAGE_CHECK(nav::sample(world, Vec3{170, 0, 170}, q, goal));
    const std::uint32_t tiles_now = nav::stats(world).tiles;
    std::printf("    after the move: %u tiles, corner chunk resident %d\n", tiles_now, residency->activated(corner));
    JAGE_CHECK(!residency->activated(corner) && !nav::sample(world, Vec3{20, 0, 20}, q, start));
    // a swap of the far chunk's package runs the same two calls: the tiles leave and come back
    const std::uint64_t hash = nav::state_hash(world);
    JAGE_CHECK(residency->refresh(world, far, tick, error));
    JAGE_CHECK(nav::state_hash(world) == hash && nav::stats(world).tiles == tiles_now);

    // a swap to packages of other settings (the index names them): the meshes are made anew for them, nothing refused
    sc::Document doc;
    std::vector<sc::Issue> issues;
    const std::string wd = dir_of(f.project, "world");
    JAGE_CHECK(doc.load(wd, issues));
    doc.singletons()["NavSettings"] = Value(jage::core::json::Object{{"profiles", Value(jage::core::json::Array{Value(jage::core::json::Object{{"radius", Value(0.6)}})})}});
    JAGE_CHECK(doc.save(wd, issues) && f.project.open(f.folder, error));
    st::MemoryWorld wide;
    JAGE_CHECK(st::bake_memory_world(f.project, "world", wide, error));
    std::vector<std::uint32_t> changed;
    JAGE_CHECK(residency->swap_packages(world, wide.parsed, wide.reader(), tick, changed, error));
    for (int i = 0; i < 40; ++i) step();
    const nav::Mesh* m = nav::mesh(world, 0);
    std::printf("    after a swap to other settings: %u tiles, radius %.2f\n", nav::stats(world).tiles, m != nullptr ? static_cast<double>(m->profile().radius) : 0.0);
    JAGE_CHECK(nav::stats(world).tiles == tiles_now && m != nullptr && m->profile().radius == 0.6f && nav::sample(world, Vec3{170, 0, 170}, q, goal));

    // the residency's end takes its tiles with its package bytes
    residency.reset();
    std::printf("    after the residency's end: %u tiles\n", nav::stats(world).tiles);
    JAGE_CHECK(nav::stats(world).tiles == 0 && !nav::sample(world, Vec3{170, 0, 170}, q, goal));

    // a world without NavSettings bakes no section 7: no mesh, and a query answers NoMesh
    JAGE_CHECK(doc.load(wd, issues));
    doc.singletons().erase("NavSettings");
    JAGE_CHECK(doc.save(wd, issues) && f.project.open(f.folder, error));
    st::MemoryWorld bare;
    JAGE_CHECK(st::bake_memory_world(f.project, "world", bare, error));
    jage::ecs::World plain;
    st::Residency r2;
    JAGE_CHECK(r2.attach(plain, bare.parsed, bare.reader(), profile, error));
    const jage::ecs::Entity s2 = plain.create<sc::Transform, st::StreamingSource>();
    plain.get<sc::Transform>(s2)->position = Vec3{32, 0, 32};
    for (std::uint64_t t = 0; t < 20; ++t) { (void)transforms.update(plain); r2.update(plain, t); r2.commit(plain, t); }
    JAGE_CHECK(r2.activated(corner) && !nav::has_mesh(plain) && nav::find_path(plain, Vec3{20, 0, 20}, Vec3{40, 0, 40}, q, corners).status == nav::NavStatus::NoMesh);
}

// Acceptance: a chunk that arrives under a resident obstacle is carved in its commit; a deactivation and a refresh in the tick of a carve
// leave the meshes whole (the sanitizer presets run this case).
JAGE_TEST(residency, a_chunk_arrives_carved_under_an_obstacle_that_stands_there) {
    const Pool pool(4);
    NavWorldFixture f;
    JAGE_CHECK(make_world("navigation-arrival", f));
    st::MemoryWorld w;
    std::string error;
    JAGE_CHECK(st::bake_memory_world(f.project, "world", w, error));
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 30);
    st::Residency residency;
    st::ResidencyProfile profile;
    profile.lead_ticks = 1;
    JAGE_CHECK(residency.attach(world, w.parsed, w.reader(), profile, error));
    sc::TransformSystem transforms;
    const jage::ecs::Entity source = world.create<sc::Transform, st::StreamingSource>();
    world.get<st::StreamingSource>(source)->activate_radius = 0;
    world.get<st::StreamingSource>(source)->load_radius = 0;
    world.get<st::StreamingSource>(source)->linger_s = 0;
    world.get<sc::Transform>(source)->position = Vec3{160, 0, 160};
    std::uint64_t tick = 0;
    const auto step = [&] { (void)transforms.update(world); residency.update(world, tick); residency.commit(world, tick); ++tick; };
    const auto until = [&](std::uint32_t unit, bool here) { for (int i = 0; i < 200 && residency.activated(unit) != here; ++i) step(); return residency.activated(unit) == here; };
    const std::uint32_t corner = w.parsed.unit_of(0, 0), far = 8;
    JAGE_CHECK(until(far, true) && !residency.activated(corner));
    // it stands where no tile is yet: a pillar through every height of the corner chunk
    const jage::ecs::Entity e = world.create();
    JAGE_CHECK(world.set(e, sc::Transform::from_position(Vec3{20, 0, 20})));
    nav::NavObstacle o;
    o.shape = nav::NavObstacleShape::Box;
    o.size = Vec3{6, 400, 6};
    JAGE_CHECK(world.set(e, o));
    sim.step_once();
    JAGE_CHECK(world.get_read<nav::NavObstacle>(e)->carved);
    world.get<sc::Transform>(source)->position = Vec3{32, 0, 32};
    JAGE_CHECK(until(corner, true));
    nav::NavQuery q;
    q.extents = Vec3{0.5f, 200, 0.5f};
    nav::NavHit hit;
    const bool under = nav::sample(world, Vec3{20, 0, 20}, q, hit), beside = nav::sample(world, Vec3{30, 0, 20}, q, hit);
    std::printf("    in the tick of its arrival: ground under the obstacle %d, beside it %d\n", under, beside);
    JAGE_CHECK(!under && beside);
    // a carve, then a refresh or a deactivation of the same chunk before the next tick
    for (int i = 0; i < 12; ++i) {
        world.get<sc::Transform>(e)->position.x = 20 + static_cast<float>(i % 3);
        sim.step_once();
        if (i % 2 == 0) {
            JAGE_CHECK(residency.refresh(world, corner, tick, error));
        } else {
            world.get<sc::Transform>(source)->position = Vec3{160, 0, 160};
            JAGE_CHECK(until(corner, false));
            world.get<sc::Transform>(source)->position = Vec3{32, 0, 32};
            JAGE_CHECK(until(corner, true));
        }
        JAGE_CHECK(!nav::sample(world, Vec3{20 + static_cast<float>(i % 3), 0, 20}, q, hit));
    }
    world.destroy(e);
    sim.step_once();
    JAGE_CHECK(nav::sample(world, Vec3{20, 0, 20}, q, hit));
}

JAGE_TEST(streamed, navigation_gets_a_lakes_clipped_surface) {
    using jage::core::json::Object;
    nav::link_navigation_components();
    jage::water::link_water_components();
    sc::Document doc;
    auto& lake = doc.create("lake", sc::LocalId{}, sc::LocalId{}, 0x5200000000000001ull);
    lake.components["Transform"] = Value(Object{});
    lake.components["Water"] = Value(Object{});
    jage::water::LakeOutline shape;
    shape.points = {{0,0},{8,0},{8,3},{4,3},{4,8},{0,8}};
    lake.components["LakeOutline"] = jage::schema::to_json(*jage::schema::find_type("LakeOutline"), &shape);
    nav::BakeTriangles g;
    nav::gather_document(doc, {}, nav::NavProfile{}, g);
    float area = 0;
    for (std::size_t i = 0; i + 2 < g.water.size(); i += 3) {
        const auto a = g.water[i], b = g.water[i+1], c = g.water[i+2];
        area += std::abs((b.x-a.x)*(c.z-a.z) - (b.z-a.z)*(c.x-a.x)) / 2;
    }
    JAGE_CHECK(area == 44);
}

// A river over a cliff: its bed up on the plateau and down in the valley lies under water, the ground the water falls past does not.
JAGE_TEST(streamed, a_waterfall_is_water_above_and_below_and_none_between) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    nav::link_navigation_components();
    jage::physics::link_physics_components();
    jage::spline::link_spline_components();
    jage::water::link_water_components();
    jage::water::link_fall_component();
    const auto vec = [](double x, double y, double z) { return Value(Array{Value(x), Value(y), Value(z)}); };
    sc::Document doc;
    sc::Entity& e = doc.create("river", sc::LocalId{}, sc::LocalId{}, 0x5200000000000001ull);
    e.components["Transform"] = Value(Object{{"position", vec(20, 0, 0)}});
    e.components["Spline"] = Value(Object{{"points", Value(Array{vec(0, 20, 2), vec(0, 20, 16), vec(0, 20, 30), vec(0, 0, 31), vec(0, 0, 45), vec(0, 0, 60)})}});
    e.components["SplineSweep"] = Value(Object{{"profile", Value(Array{Value(Array{Value(-3.0), Value(0.0)}), Value(Array{Value(3.0), Value(0.0)})})}});
    e.components["Water"] = Value(Object{{"kind", Value(std::string("River"))}, {"flow_speed", Value(2.0)}});
    const auto between = [&](const nav::BakeTriangles& g) {
        std::size_t n = 0;
        for (const Vec3& v : g.water) n += v.y > 1 && v.y < 19 ? 1u : 0u;
        return n;
    };
    nav::BakeTriangles g;
    nav::gather_document(doc, {}, nav::NavProfile{}, g);
    float low = 1e9f, high = -1e9f, north = 0;
    for (const Vec3& v : g.water) { low = std::min(low, v.y); high = std::max(high, v.y); north = std::max(north, v.z); }
    std::printf("    %zu corners of water from %.2f to %.2f m, %zu between; to z %.1f\n", g.water.size(), static_cast<double>(low), static_cast<double>(high), between(g), static_cast<double>(north));
    JAGE_CHECK(g.water.size() > 60 && std::fabs(low) < 0.1f && std::fabs(high - 20) < 0.1f && north > 59 && between(g) == 0);
    // switched off the ribbon hangs over the cliff as it did
    e.components["WaterFall"] = Value(Object{{"falls", Value(false)}});
    nav::BakeTriangles ribbon;
    nav::gather_document(doc, {}, nav::NavProfile{}, ribbon);
    JAGE_CHECK(between(ribbon) > 0);
}

JAGE_TEST(streamed, a_ray_reaches_the_ramp_above_a_lower_ramp_at_each_tile_size) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    nav::link_navigation_components();
    jage::physics::link_physics_components();
    sc::Document doc;
    const auto vec = [](double x, double y, double z) { return Value(Array{Value(x), Value(y), Value(z)}); };
    std::uint64_t id = 1;
    const auto box = [&](const char* name, Value at, Value size, bool inclined = false) {
        sc::Entity& e = doc.create(name, sc::LocalId{}, sc::LocalId{}, id++);
        const Value rotation(Array{Value(inclined ? 0.199586 : 0.0), Value(0.0), Value(0.0), Value(inclined ? 0.97988 : 1.0)});
        e.components["Transform"] = Value(Object{{"position", std::move(at)}, {"rotation", rotation}});
        e.components["Collider"] = Value(Object{{"shape", Value(std::string("Box"))}, {"size", std::move(size)}});
    };
    box("entry", vec(0, -0.15, -18), vec(20, 0.3, 8));
    box("left", vec(-4, -0.15, -42), vec(12, 0.3, 40));
    box("right", vec(4, -0.15, -58), vec(4, 0.3, 56));
    box("wall", vec(1.625, 1.4, -22), vec(1.05, 2.8, 0.3));
    box("lower", vec(0, -3.55, -38.003), vec(29.9, 0.3, 47.994));
    box("inside", vec(2, -2, -24), vec(0.3, 2.8, 4.3));
    box("outside", vec(6, -2, -24), vec(0.3, 2.8, 4.3));
    box("upper ramp", vec(4, 1.5426, -25.825), vec(3.66, 0.3, 9.0728), true);
    box("lower ramp", vec(4, -1.8574, -25.825), vec(3.66, 0.3, 9.0728), true);

    nav::NavSettings settings;
    auto& p = settings.profiles.emplace_back();
    p.height = 1.25f;
    p.radius = 0.43f;
    p.climb = 0.3f;
    p.slope = 50;
    p.cell = 0.125f;
    p.cell_height = 0.05f;
    nav::BakeTriangles g;
    nav::gather_document(doc, {}, p, g);
    for (const float tile : {16.0f, 8.0f, 12.0f, 20.0f, 24.0f}) {
        p.tile = tile;
        std::vector<nav::BakedTile> tiles;
        std::string error;
        JAGE_CHECK(nav::bake_tiles(settings, 0, g, nav::tiles_touched(p, g), tiles, error));
        auto mesh = nav::Mesh::create(settings, 0, 256, error);
        JAGE_CHECK(mesh != nullptr);
        if (!mesh) return;
        for (const auto& t : tiles) JAGE_CHECK(mesh->add_tile_copy(t.mesh_data, error));
        nav::RayResult ray;
        const bool found = mesh->raycast({4, 0, -19}, {4, 0.4f, -24}, {}, ray);
        std::printf("    %.0f m tiles: deck ray t %.4f, height %.3f m\n", static_cast<double>(tile), static_cast<double>(ray.t), static_cast<double>(ray.point.y));
        JAGE_CHECK(found && !ray.hit && ray.t == 1);
        nav::NavHit end;
        JAGE_CHECK(mesh->sample({4, 0.95f, -24}, {}, end) && std::abs(end.point.y - 0.95f) < 0.2f);
    }
}

// Acceptance: colliders marked as water are no ground, and the swim depth is measured from them: a flat slab as a static record of a
// package, a sloped one and a trigger as entity rows.
JAGE_TEST(streamed, colliders_marked_as_water_are_a_water_surface) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    nav::link_navigation_components();
    jage::physics::link_physics_components();
    const auto vec = [](double x, double y, double z) { return Value(Array{Value(x), Value(y), Value(z)}); };
    sc::Document doc;
    const auto slab = [&](const char* name, Value position, Value rotation, Value size, bool water, bool trigger) {
        sc::Entity& e = doc.create(name, sc::LocalId{}, sc::LocalId{}, 0x5200000000000000ull + std::hash<std::string>{}(name) % 0xffffffull);
        e.components["Transform"] = Value(Object{{"position", std::move(position)}, {"rotation", std::move(rotation)}});
        e.components["Collider"] = Value(Object{{"shape", Value(std::string("Box"))}, {"size", std::move(size)}, {"trigger", Value(trigger)}});
        if (water) e.components["NavModifier"] = Value(Object{{"water", Value(true)}});
    };
    const Value upright(Array{Value(0.0), Value(0.0), Value(0.0), Value(1.0)});
    slab("floor", vec(32, -0.5, 32), upright, vec(64, 1, 64), false, false);
    slab("flat", vec(12, 1.95, 16), upright, vec(16, 0.1, 16), true, true);
    // 20 m long, 10 degrees about z: its upper face from about 0.2 m over the floor to 3.6 m
    slab("sloped", vec(44, 1.85, 16), Value(Array{Value(0.0), Value(0.0), Value(0.0871557427), Value(0.9961946981)}), vec(20, 0.1, 16), true, false);
    nav::NavSettings s;
    s.profiles.push_back(nav::NavProfile{});
    s.profiles[0].max_water_depth = 1.155f;
    nav::BakeTriangles g;
    nav::gather_document(doc, {}, s.profiles[0], g);
    std::vector<nav::BakedTile> tiles;
    std::string error;
    JAGE_CHECK(nav::bake_tiles(s, 0, g, nav::tiles_touched(s.profiles[0], g), tiles, error));
    const std::unique_ptr<nav::Mesh> m = nav::Mesh::create(s, 0, 16, error);
    for (const nav::BakedTile& b : tiles) JAGE_CHECK(m->add_tile_copy(b.mesh_data, error));
    nav::NavQuery tight;
    tight.extents = Vec3{0.3f, 8, 0.3f};
    nav::NavHit hit;
    const bool under_flat = m->sample(Vec3{12, 0, 16}, tight, hit), deep = m->sample(Vec3{51, 0, 16}, tight, hit), shallow = m->sample(Vec3{38, 0, 16}, tight, hit);
    std::printf("    ground under the flat water %d, under the deep end of the sloped %d, under its shallow end %d at %.2f\n", under_flat, deep, shallow, static_cast<double>(hit.point.y));
    JAGE_CHECK(!under_flat && !deep && shallow && hit.point.y < 0.2f);

    // the same in a package, whose collider alone is a static record
    NavWorldFixture f;
    JAGE_CHECK(make_world("navigation-water", f));
    st::MemoryWorld plain, wet;
    JAGE_CHECK(st::bake_memory_world(f.project, "world", plain, error));
    std::vector<std::vector<std::uint8_t>> keep;
    std::unique_ptr<nav::Mesh> w = mesh_of(plain, keep);
    nav::NavQuery q;
    q.extents = Vec3{2, 50, 2};
    nav::NavHit ground;
    JAGE_CHECK(w != nullptr && w->sample(Vec3{100, 0, 100}, q, ground));
    JAGE_CHECK(add_entity(f, "001_001", "plane", Vec3{ground.point.x, ground.point.y + 4, ground.point.z}, "Collider", Value(Object{{"shape", Value(std::string("Box"))}, {"size", vec(12, 0.1, 12)}})));
    sc::Document chunk;
    std::vector<sc::Issue> issues;
    const std::string dir = dir_of(f.project, "world/001_001");
    JAGE_CHECK(chunk.load(dir, issues));
    for (const sc::LocalId id : chunk.all())
        if (sc::Entity* e = chunk.find(id); e != nullptr && e->name == "plane") e->components["NavModifier"] = Value(Object{{"water", Value(true)}});
    JAGE_CHECK(chunk.save(dir, issues) && f.project.open(f.folder, error) && st::bake_memory_world(f.project, "world", wet, error));
    w = mesh_of(wet, keep);
    tight.extents = Vec3{0.3f, 50, 0.3f};
    const bool drowned = w != nullptr && !w->sample(ground.point, tight, hit);
    std::printf("    under the plane of a package: no ground %d (ground at %.2f, %.2f, %.2f; found %.2f, %.2f, %.2f)\n", drowned, static_cast<double>(ground.point.x), static_cast<double>(ground.point.y), static_cast<double>(ground.point.z),
                static_cast<double>(hit.point.x), static_cast<double>(hit.point.y), static_cast<double>(hit.point.z));
    JAGE_CHECK(drowned);
}

// Acceptance: a path enters a graph chunk through its door. The graph chunk bakes its own floor on its own stack of layers; the door joins
// it to the grid only while both chunks are resident, and a teleport into it is taken only while it is resident.
JAGE_TEST(doors, a_path_enters_a_graph_chunk_through_its_door) {
    const Pool pool(0);
    NavWorldFixture f;
    JAGE_CHECK(make_world("navigation-doors", f));
    constexpr float kTop = 100;
    const auto box = [](double x, double y, double z) {
        return Value(jage::core::json::Object{{"shape", Value(std::string("Box"))}, {"size", Value(jage::core::json::Array{Value(x), Value(y), Value(z)})}});
    };
    // a pad in grid chunk 001_001 and the vault's floor beside it at the same height, joined by a door in the plane x = 96
    JAGE_CHECK(add_entity(f, "001_001", "pad", Vec3{80, kTop - 0.5f, 96}, "Collider", box(32, 1, 12)));
    sc::ChunkPortal door;
    door.kind = sc::PortalKind::Door;
    door.position[0] = 96;
    door.position[1] = static_cast<double>(kTop) + 2;
    door.position[2] = 96;
    door.rotation[1] = std::sqrt(0.5);
    door.rotation[3] = std::sqrt(0.5);
    door.aperture = {{-2.0, -2.0}, {2.0, -2.0}, {2.0, 2.0}, {-2.0, 2.0}};
    std::string error;
    std::vector<sc::Issue> issues;
    sc::Document vault;
    vault.set_kind(sc::DocumentKind::Chunk);
    vault.set_name("world/vault");
    sc::ChunkBounds bounds;
    bounds.set = true;
    bounds.min[0] = 96;
    bounds.min[1] = 90;
    bounds.min[2] = 88;
    bounds.max[0] = 128;
    bounds.max[1] = 110;
    bounds.max[2] = 104;
    vault.set_bounds(bounds);
    door.to = "001_001";
    vault.set_portals({door});
    JAGE_CHECK(f.project.save_document("world/vault", vault, issues, error, false));
    JAGE_CHECK(f.project.open(f.folder, error));
    JAGE_CHECK(add_entity(f, "vault", "floor", Vec3{112, kTop - 0.5f, 96}, "Collider", box(32, 1, 12)));
    sc::Document cell;
    const std::string cd = dir_of(f.project, "world/001_001");
    JAGE_CHECK(cell.load(cd, issues));
    std::vector<sc::ChunkPortal> portals = cell.portals();
    door.to = "vault";
    portals.push_back(door);
    cell.set_portals(std::move(portals));
    JAGE_CHECK(cell.save(cd, issues) && f.project.open(f.folder, error));
    st::MemoryWorld w;
    if (!st::bake_memory_world(f.project, "world", w, error)) std::printf("    bake: %s\n", error.c_str());
    const st::WorldIndex& index = w.parsed;
    const std::uint32_t vault_chunk = index.find("vault");
    JAGE_CHECK(vault_chunk != st::kNoChunk && index.is_graph(vault_chunk) && index.portals().size() == 1);
    // the vault's tiles lie on graph chunk 0's stack, layers 64 to 127
    st::ServerPackage view;
    JAGE_CHECK(st::decode_server_package(w.packages[vault_chunk], view, error) && !view.navigation.empty());
    nav::TileSet own;
    JAGE_CHECK(nav::read_tile_set(view.navigation, own, error) && !own.profiles[0].tiles.empty());
    for (const nav::BakedTile& t : own.profiles[0].tiles) JAGE_CHECK(t.layer >= nav::kLayersPerStack && t.layer < 2 * nav::kLayersPerStack);

    jage::ecs::World world;
    st::Residency residency;
    st::ResidencyProfile profile;
    profile.lead_ticks = 1;
    JAGE_CHECK(residency.attach(world, index, w.reader(), profile, error));
    sc::TransformSystem transforms;
    const jage::ecs::Entity source = world.create<sc::Transform, st::StreamingSource>();
    st::StreamingSource& src = *world.get<st::StreamingSource>(source);
    src.activate_radius = 0;
    src.load_radius = 0;
    src.linger_s = 0;
    world.get<sc::Transform>(source)->position = Vec3{80, kTop + 1, 96};
    std::uint64_t tick = 0;
    jage::sim::Simulation sim(world, 30);
    const auto step = [&] { (void)transforms.update(world); residency.update(world, tick); residency.commit(world, tick); sim.step_once(); ++tick; };
    for (int i = 0; i < 20; ++i) step();
    // a teleport row from the pad into the vault
    const jage::ecs::Entity teleport = world.create();
    nav::NavLink tl;
    tl.start = Vec3{70, kTop, 92};
    tl.end = Vec3{124, kTop, 100};
    tl.cost = 0.5f;
    tl.bidirectional = false;
    tl.kind = nav::NavLinkKind::Teleport;
    JAGE_CHECK(world.set(teleport, tl));
    step();
    nav::NavQuery q;
    Vec3 corners[64];
    nav::NavPathLink links[8];
    const nav::PathResult shut = nav::find_path(world, Vec3{90, kTop, 96}, Vec3{120, kTop, 96}, q, corners, {}, links);
    std::printf("    vault resident %d: path status %d partial %d, %u links, %u link edges\n", residency.activated(vault_chunk), static_cast<int>(shut.status), shut.partial, shut.links, nav::stats(world).links);
    // a box over a resident tile it misses finds no polygon: the vault's floor height over the terrain of 001_001
    nav::NavHit above;
    JAGE_CHECK(!nav::sample(world, Vec3{120, kTop, 96}, q, above));
    JAGE_CHECK(!residency.activated(vault_chunk) && shut.partial && shut.links == 0 && nav::stats(world).links == 0);
    world.get<st::StreamingSource>(source)->activate_radius = 1;
    world.get<st::StreamingSource>(source)->load_radius = 1;
    for (int i = 0; i < 20; ++i) step();
    JAGE_CHECK(residency.activated(vault_chunk));
    const nav::PathResult through = nav::find_path(world, Vec3{90, kTop, 96}, Vec3{104, kTop, 96}, q, corners, {}, links);
    std::printf("    door: status %d partial %d, %u corners, %u links (link %llu), %u link edges\n", static_cast<int>(through.status), through.partial, through.corners, through.links,
                static_cast<unsigned long long>(links[0].link.id), nav::stats(world).links);
    JAGE_CHECK(through.status == nav::NavStatus::Complete && !through.partial && through.links == 1 && links[0].link.id == 0);
    JAGE_CHECK(nav::StableId{links[0].from}.layer() < nav::kLayersPerStack && nav::StableId{links[0].to}.layer() >= nav::kLayersPerStack);
    const nav::PathResult jump = nav::find_path(world, Vec3{70, kTop, 96}, Vec3{124, kTop, 100}, q, corners, {}, links);
    std::printf("    teleport: status %d, %u links (link %llu)\n", static_cast<int>(jump.status), jump.links, static_cast<unsigned long long>(links[0].link.id));
    JAGE_CHECK(jump.status == nav::NavStatus::Complete && !jump.partial && jump.links == 1 && links[0].link.id == teleport.id());

    // a body its own motor moves walks through the door: only its polygon changes, nothing carries it
    world.destroy(teleport);
    const jage::ecs::Entity walker = world.create();
    nav::NavAgent agent;
    agent.drive = nav::NavDrive::Velocity;
    JAGE_CHECK(world.set(walker, sc::Transform::from_position(Vec3{90, kTop, 96})) && world.set(walker, agent) && nav::set_destination(world, walker, Vec3{104, kTop, 96}));
    std::uint32_t entered = 0, left = 0;
    float most = 0;
    for (int i = 0; i < 300 && world.get_read<nav::NavAgent>(walker)->state != nav::NavAgentState::Arrived; ++i) {
        const Vec3 before = world.get_read<sc::Transform>(walker)->position;
        step();
        Vec3& p = world.get<sc::Transform>(walker)->position;
        most = std::max(most, std::fabs(p.x - before.x));
        const Vec3 v = world.get_read<nav::NavAgent>(walker)->desired_velocity;
        p.x += v.x / 30;
        p.z += v.z / 30;
        entered += static_cast<std::uint32_t>(nav::links_entered(world).size());
        left += static_cast<std::uint32_t>(nav::links_left(world).size());
    }
    const float x = world.get_read<sc::Transform>(walker)->position.x;
    std::printf("    walker: at x %.2f, entered %u left %u, navigation moved it %.3f m\n", static_cast<double>(x), entered, left, static_cast<double>(most));
    JAGE_CHECK(std::fabs(x - 104) < 0.1f && entered == 1 && left == 1 && most == 0);
}

// Acceptance (row single scene): a scene outside a world with NavSettings brings its tiles when the scene flow loads it and takes them when it
// goes; the file a build ships is what is read, and one baked with other settings is refused.
JAGE_TEST(scene, a_scene_brings_its_tiles_and_takes_them_with_it) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    const Pool pool(0);
    nav::link_navigation_components();
    nav::link_navigation_assets();
    jage::physics::link_physics_components();
    const jage::test::TempDir dir("navigation-scene", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "demo", error));
    sc::Project project;
    JAGE_CHECK(project.open(dir.path(), error));
    std::vector<sc::Issue> issues;
    const auto vec = [](double x, double y, double z) { return Value(Array{Value(x), Value(y), Value(z)}); };
    const auto settings = [](double radius) { return Value(Object{{"profiles", Value(Array{Value(Object{{"radius", Value(radius)}})})}}); };
    sc::Document arena;
    arena.set_name("arena");
    const auto box = [&](const char* name, Value at, Value size) {
        sc::Entity& e = arena.create(name, sc::LocalId{}, sc::LocalId{}, 0x5300000000000000ull + std::hash<std::string>{}(name) % 0xffffffull);
        e.components["Transform"] = Value(Object{{"position", std::move(at)}});
        e.components["Collider"] = Value(Object{{"shape", Value(std::string("Box"))}, {"size", std::move(size)}});
    };
    box("floor", vec(32, -0.5, 32), vec(64, 1, 64));
    box("wall", vec(32, 1.5, 24), vec(2, 3, 48));
    arena.singletons()["NavSettings"] = settings(0.4);
    JAGE_CHECK(project.add_document("arena", "scene") && project.save_document("arena", arena, issues, error, false) && project.save(error));
    JAGE_CHECK(project.open(dir.path(), error));

    std::vector<std::uint8_t> bytes;
    bool present = false;
    std::vector<nav::MissingTile> missing;
    sc::Document loaded;
    JAGE_CHECK(project.load_document("arena", loaded, issues, error) && nav::bake_scene_tiles(project, loaded, bytes, present, missing, error) && present && missing.empty() && !bytes.empty());

    const Vec3 from{20, 0, 10}, to{44, 0, 10};
    Vec3 corners[64];
    jage::ecs::World world;
    sc::SceneManager flow(world, project);
    const auto load = [&](const char* name) { issues.clear(); return flow.load(name, sc::LoadMode::Single, issues).valid(); };
    JAGE_CHECK(load("arena"));
    const nav::PathResult baked = nav::find_path(world, from, to, nav::NavQuery{}, corners);
    const std::uint64_t hash = nav::state_hash(world);
    JAGE_CHECK(load("main"));
    const bool gone = !nav::has_mesh(world);
    // the shipped file, read before anything bakes: a truncated one is refused, the whole one gives the same meshes
    const std::string file = jage::platform::join(dir.path(), "nav/arena.jagenav");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(dir.path(), "nav")) && jage::platform::write_file(file, std::span<const std::uint8_t>(bytes).first(bytes.size() / 2)));
    JAGE_CHECK(load("arena"));
    const bool cut_refused = !nav::has_mesh(world);
    JAGE_CHECK(load("main") && jage::platform::write_file(file, bytes) && load("arena"));
    const bool same = nav::has_mesh(world) && nav::state_hash(world) == hash;
    JAGE_CHECK(load("main"));
    arena.singletons()["NavSettings"] = settings(0.6);
    JAGE_CHECK(project.save_document("arena", arena, issues, error, false) && load("arena"));
    const bool stale_refused = !nav::has_mesh(world);
    std::printf("    path round the wall: status %d partial %d, %u corners; gone with the scene %d; the shipped file the same %d; cut refused %d, other settings refused %d\n", static_cast<int>(baked.status), baked.partial,
                baked.corners, gone, same, cut_refused, stale_refused);
    JAGE_CHECK(baked.status == nav::NavStatus::Complete && !baked.partial && baked.corners >= 4 && gone && same && cut_refused && stale_refused);
}

// Bug: a scene loaded beside the frames had its tiles read or baked on the frame that took it in.
JAGE_TEST(scene, a_scene_loaded_beside_the_frames_enters_with_the_tiles_its_job_made) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    const Pool pool(2);
    nav::link_navigation_components();
    nav::link_navigation_assets();
    jage::physics::link_physics_components();
    const jage::test::TempDir dir("navigation-scene-beside", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "demo", error));
    sc::Project project;
    JAGE_CHECK(project.open(dir.path(), error));
    std::vector<sc::Issue> issues;
    sc::Document arena;
    arena.set_name("arena");
    sc::Entity& floor = arena.create("floor", sc::LocalId{}, sc::LocalId{}, 0x5300000000000001ull);
    floor.components["Transform"] = Value(Object{{"position", Value(Array{Value(32.0), Value(-0.5), Value(32.0)})}});
    floor.components["Collider"] = Value(Object{{"shape", Value(std::string("Box"))}, {"size", Value(Array{Value(64.0), Value(1.0), Value(64.0)})}});
    arena.singletons()["NavSettings"] = Value(Object{});
    JAGE_CHECK(project.add_document("arena", "scene") && project.save_document("arena", arena, issues, error, false) && project.save(error) && project.open(dir.path(), error));
    jage::ecs::World world;
    sc::SceneManager flow(world, project);
    flow.set_deterministic(false);
    const jage::core::FrameThread frames("test");
    const jage::test::HangDeadline wait(120);
    for (const bool cached : {false, true}) {
        jage::core::reset_frame_load_waits();
        const sc::SceneHandle handle = flow.load_async("arena", sc::LoadMode::Single);
        const auto in = [&] { const sc::LoadedScene* rec = flow.scene(handle); return rec != nullptr && rec->state == sc::SceneState::Loaded; };
        while (!in() && wait.open()) { flow.frame(); jage::platform::sleep_ns(1'000'000); }
        JAGE_CHECK(in() && nav::has_mesh(world));
        std::printf("    %s: %llu waits of the frame\n", cached ? "from the cache" : "baked", static_cast<unsigned long long>(jage::core::frame_load_waits().count));
        JAGE_CHECK(jage::core::frame_load_waits().count == 0);
        const sc::SceneHandle main = flow.load_async("main", sc::LoadMode::Single);
        const auto gone = [&] { const sc::LoadedScene* rec = flow.scene(main); return rec != nullptr && rec->state == sc::SceneState::Loaded && !nav::has_mesh(world); };
        while (!gone() && wait.open()) { flow.frame(); jage::platform::sleep_ns(1'000'000); }
        JAGE_CHECK(gone());
    }
}

namespace {

// the tiles a job writes into the derivation cache, held in the write until `go_on`; whoever destroys it waits for the job to leave
struct HeldBake {
    std::atomic<int> held{0}, inside{0};
    std::atomic<bool> go_on{false};
    HeldBake() { jage::platform::detail::set_write_pause(&HeldBake::write, this); }
    ~HeldBake() {
        go_on = true;
        while (inside != 0) jage::platform::sleep_ns(1'000'000);
        jage::platform::detail::set_write_pause(nullptr, nullptr);
    }
    static void write(void* user, std::string_view path) {
        HeldBake& h = *static_cast<HeldBake*>(user);
        if (path.find("cache/derived") == std::string_view::npos) return;
        ++h.inside;
        ++h.held;
        const jage::test::HangDeadline wait(20);
        while (!h.go_on && wait.open()) jage::platform::sleep_ns(1'000'000);
        --h.inside;
    }
};

// a project with the scenes `arena` and `yard`, each a floor with navigation settings, and an empty `main`
void make_floors(const std::string& folder, sc::Project& project, bool nameless_mesh = false) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    nav::link_navigation_components();
    nav::link_navigation_assets();
    jage::physics::link_physics_components();
    std::string error;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(sc::Project::create(folder, "demo", error) && project.open(folder, error));
    for (const auto& [name, side] : {std::pair<const char*, double>{"arena", 64.0}, {"yard", 48.0}}) {
        sc::Document doc;
        doc.set_name(name);
        sc::Entity& floor = doc.create("floor", sc::LocalId{}, sc::LocalId{}, 0x5300000000000001ull);
        floor.components["Transform"] = Value(Object{{"position", Value(Array{Value(32.0), Value(-0.5), Value(32.0)})}});
        floor.components["Collider"] = Value(Object{{"shape", Value(std::string("Box"))}, {"size", Value(Array{Value(side), Value(1.0), Value(side)})}});
        if (nameless_mesh) {
            sc::Entity& prop = doc.create("prop", sc::LocalId{}, sc::LocalId{}, 0x5300000000000002ull);
            prop.components["Transform"] = Value(Object{});
            prop.components["Collider"] = Value(Object{{"shape", Value(std::string("Mesh"))}});
        }
        doc.singletons()["NavSettings"] = Value(Object{});
        JAGE_CHECK(project.add_document(name, "scene") && project.save_document(name, doc, issues, error, false));
    }
    JAGE_CHECK(project.save(error) && project.open(folder, error));
}

}  // namespace

// Bug: the bake of a scene that loads had no end but its own: the thread that ended the game or unloaded the scene waited for all its tiles.
JAGE_TEST(scene, a_load_that_goes_waits_for_no_tile_and_holds_no_later_load) {
    const jage::test::TempDir dir("navigation-load-goes", false);
    const Pool pool(8);  // three background jobs at once: the held bake leaves room for the next load
    sc::Project project;
    make_floors(dir.path(), project);
    jage::ecs::World world;
    const jage::core::FrameThread frames("test");
    const jage::test::HangDeadline wait(120);
    const auto step = [&](sc::SceneManager& flow) { flow.frame(); jage::platform::sleep_ns(1'000'000); };
    {
        HeldBake bake;
        auto flow = std::make_unique<sc::SceneManager>(world, project);
        (void)flow->load_async("arena", sc::LoadMode::Single);
        while (bake.held == 0 && wait.open()) step(*flow);
        jage::core::reset_frame_load_waits();
        flow.reset();
        const auto waits = jage::core::frame_load_waits();
        std::printf("    the game ends in the bake: %llu waits of the frame%s%s\n", static_cast<unsigned long long>(waits.count), waits.causes.empty() ? "" : ", ", waits.causes.empty() ? "" : waits.causes.front().c_str());
        JAGE_CHECK(bake.inside == 1 && waits.count == 0);
    }
    {
        HeldBake bake;
        sc::SceneManager flow(world, project);
        const sc::SceneHandle yard = flow.load_async("yard", sc::LoadMode::Single);
        while (bake.held == 0 && wait.open()) step(flow);
        jage::core::reset_frame_load_waits();
        JAGE_CHECK(flow.unload(yard));
        const sc::SceneHandle main = flow.load_async("main", sc::LoadMode::Single);
        const auto in = [&] { const sc::LoadedScene* rec = flow.scene(main); return rec != nullptr && rec->state == sc::SceneState::Loaded; };
        while (!in() && wait.open()) step(flow);
        std::printf("    a scene unloaded in the bake: the next one in %d, the bake still held %d\n", in(), bake.inside.load());
        JAGE_CHECK(in() && bake.inside == 1 && flow.pending() == 0 && jage::core::frame_load_waits().count == 0);
    }
}

// Bug: a release of unused collider meshes walked the world a bake fills on its job, while the job wrote it.
JAGE_TEST(scene, a_release_looks_into_no_world_that_a_bake_fills) {
    constexpr std::uint64_t kUnused = 0x5e1ea5e0000006a1ull;
    const jage::test::TempDir dir("navigation-release-beside", false);
    const Pool pool(4);
    sc::Project project;
    make_floors(dir.path(), project, true);
    // the sync of the bake's world says on its job that the prop's collider names no mesh: the job stays there
    struct Held {
        std::uint64_t test = jage::platform::current_thread_id();
        std::atomic<bool> there{false}, go_on{false};
        jage::core::DiagnosticSink before = nullptr;
        void* before_user = nullptr;
    } held;
    held.before = jage::core::diagnostic_sink(&held.before_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        Held& h = *static_cast<Held*>(user);
        if (d.message.find("has no triangles") == std::string_view::npos || jage::platform::current_thread_id() == h.test || h.there.exchange(true)) return;
        const jage::test::HangDeadline wait(20);
        while (!h.go_on && wait.open()) jage::platform::sleep_ns(1'000'000);
    }, &held);
    {
        const std::vector<Vec3> quad{{0, 0, 0}, {0, 0, 1}, {1, 0, 1}};
        const std::vector<std::uint32_t> indices{0, 1, 2};
        jage::physics::bind_mesh(kUnused, quad, indices, jage::physics::MeshOwner::Scenes);
        jage::ecs::World world;
        sc::SceneManager flow(world, project);
        const sc::SceneHandle arena = flow.load_async("arena", sc::LoadMode::Single);
        const jage::test::HangDeadline wait(120);
        while (!held.there && wait.open()) jage::platform::sleep_ns(1'000'000);
        jage::scene::AssetUsers users(std::vector<std::uint64_t>{kUnused});
        const std::size_t freed = jage::physics::release_unused_meshes(users);
        std::printf("    in the bake's sync: %zu freed, %llu rows walked\n", freed, static_cast<unsigned long long>(users.rows));
        JAGE_CHECK(held.there && freed == 1 && users.rows == 0);
        held.go_on = true;
        flow.wait(arena);
        JAGE_CHECK(nav::has_mesh(world));
    }
    jage::core::set_diagnostic_sink(held.before, held.before_user);
}

namespace {

// a game's component as a script reload registers it, without a module: ten fields fill the last 40 of its `size` bytes
bool register_game_type(std::uint32_t size) {
    static constexpr const char* kNames[] = {"f0", "f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9"};
    JageFieldDesc fields[10]{};
    for (std::uint32_t i = 0; i < 10; ++i) fields[i] = JageFieldDesc{kNames[i], nullptr, static_cast<std::uint32_t>(jage::schema::Kind::F32), size - 40 + 4 * i, 4, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, nullptr};
    const JageTypeDesc type{"NavBakeGrows", "", 1, size, 4, JAGE_TYPE_COMPONENT, fields, nullptr, 10, 0, nullptr, nullptr, 0, 0, nullptr};
    std::string error;
    const jage::scripting::RelayoutScope relayout;
    return jage::scripting::register_types(std::span<const JageTypeDesc>(&type, 1), error);
}

}  // namespace

// Bug: the bake read the types of the whole scene in one go, and a script reload whose types changed was refused after 100 ms. Its world
// held the game's types too: a component that grew in between was written over the transforms beside it.
JAGE_TEST(scene, a_type_changes_while_a_bake_fills_its_world) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    const jage::test::TempDir dir("navigation-types-change", false);
    sc::Project project;
    make_floors(dir.path(), project);
    std::vector<sc::Issue> issues;
    std::string error;
    JAGE_CHECK(register_game_type(48) && jage::core::fnv1a64("NavBakeGrows") < jage::ecs::type_id<sc::Transform>());  // its column lies before the transforms
    Object threes;
    for (int i = 0; i < 10; ++i) threes.emplace_back("f" + std::to_string(i), Value(3.0));
    std::vector<nav::MissingTile> missing;
    bool present = false, baked = false;
    int refused = 0, changed = 0;
    std::int64_t longest = 0;
    std::vector<std::uint8_t> bytes[2];
    for (const bool game : {false, true}) {
        sc::Document doc;
        JAGE_CHECK(project.load_document("arena", doc, issues, error));
        for (int i = 0; i < 40'000; ++i) {  // inside the floor, so the tiles stay as they are
            sc::Entity& e = doc.create("block", sc::LocalId{}, sc::LocalId{});
            e.components["Transform"] = Value(Object{{"position", Value(Array{Value(2.0 + i % 60), Value(-0.5), Value(2.0 + i / 60 % 60)})}});
            e.components["Collider"] = Value(Object{{"shape", Value(std::string("Box"))}, {"size", Value(Array{Value(0.5), Value(0.5), Value(0.5)})}});
            if (game) e.components["NavBakeGrows"] = Value(threes);
        }
        if (!game) { JAGE_CHECK(nav::bake_scene_tiles(project, doc, bytes[0], present, missing, error)); continue; }
        std::atomic<bool> over{false};
        std::thread bake([&] {
            baked = nav::bake_scene_tiles(project, doc, bytes[1], present, missing, error);
            over = true;
        });
        for (; !over; ++changed) {
            jage::platform::sleep_ns(20'000'000);
            const std::int64_t began = jage::platform::monotonic_ns();
            refused += register_game_type(static_cast<std::uint32_t>(96 + 48 * std::min(changed, 40))) ? 0 : 1;
            longest = std::max(longest, jage::platform::monotonic_ns() - began);
        }
        bake.join();
    }
    std::printf("    %d changes, %d refused, the longest %.1f ms; baked %d, the same tiles %d\n", changed, refused, static_cast<double>(longest) / 1e6, baked, bytes[0] == bytes[1]);
    JAGE_CHECK(changed > 1 && refused * 10 < changed && baked && present && missing.empty());  // a loaded machine may refuse one
    JAGE_CHECK(!bytes[0].empty() && bytes[0] == bytes[1]);
}

namespace {

// into `doc`: every component the tiles come from
void add_every_form(sc::Document& doc) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    const auto text = [](const char* s) { return Value(std::string(s)); };
    const auto vec = [](double x, double y, double z) { return Value(Array{Value(x), Value(y), Value(z)}); };
    doc.singletons()["NavSettings"] = Value(Object{{"profiles", Value(Array{Value(Object{{"radius", Value(0.5)}, {"max_water_depth", Value(1.0)}})})}});
    const auto put = [&](const char* name, Value at, Object components, sc::LocalId parent = {}) {
        sc::Entity& e = doc.create(name, parent, sc::LocalId{}, jage::core::fnv1a64(name) >> 1);
        e.components["Transform"] = Value(Object{{"position", std::move(at)}});
        for (auto& [type, value] : components) e.components[type] = std::move(value);
        return e.id;
    };
    const auto box = [&](double x, double y, double z) { return Value(Object{{"shape", text("Box")}, {"size", vec(x, y, z)}}); };
    const Value solid(Object{{"shape", text("Csg")}});
    const sc::LocalId house = put("house", vec(10, 0, 10), {{"CsgCombine", Value(Object{{"collider", text("Exact")}})}, {"Collider", solid}});
    (void)put("hull", vec(0, 1, 0), {{"CsgBrush", Value(Object{{"size", vec(6, 2, 6)}})}}, house);
    (void)put("gap", vec(0, 1, 0), {{"CsgBrush", Value(Object{{"operation", text("Subtract")}, {"size", vec(2, 3, 8)}})}}, house);
    (void)put("rock", vec(24, 1, 10), {{"CsgBody", Value(Object{{"source", Value(Object{{"size", vec(3, 2, 3)}})}})}, {"Collider", solid}});
    (void)put("crate", vec(34, 0.25, 10), {{"Collider", box(3, 0.5, 3)}, {"RigidBody", Value(Object{{"motion", text("Dynamic")}})}});
    (void)put("ghost", vec(44, 0.5, 10), {{"Collider", box(3, 1, 3)}, {"NavModifier", Value(Object{{"ignore", Value(true)}})}});
    (void)put("mud", vec(54, 0, 10), {{"NavModifierVolume", Value(Object{{"size", vec(4, 2, 4)}, {"area", Value(0.0)}})}});
    (void)put("lake", vec(10, 1.5, 30), {{"Water", Value(Object{{"kind", text("Lake")}, {"size", vec(8, 2, 8)}})}});
    (void)put("river", vec(30, 2.5, 30), {{"Water", Value(Object{{"kind", text("River")}})}, {"SplineSweep", Value(Object{})}, {"Spline", Value(Object{{"points", Value(Array{vec(0, 0, 0), vec(8, 0, 0), vec(16, 0, 4)})}})}});
    const sc::LocalId hill = put("hill", vec(0, 0, 0), {});
    doc.find(hill)->components.erase("Transform");
    doc.find(hill)->components["AffineTransform"] = Value(Object{{"matrix", Value(Array{Value(1.0), Value(0.0), Value(0.0), Value(0.0), Value(1.0), Value(0.0), Value(0.0), Value(0.0), Value(1.0), Value(20.0), Value(0.0), Value(50.0)})}});
    (void)put("step", vec(0, 0.25, 0), {{"Collider", box(4, 0.5, 4)}}, hill);
}

}  // namespace

JAGE_TEST(scene, a_pending_mesh_refuses_the_bake_before_the_cache_is_written) {
    namespace pf = jage::platform;
    using jage::core::json::Object;
    const jage::test::TempDir dir("navigation-mesh-import", false);
    const Pool pool(4);
    sc::Project project;
    make_floors(dir.path(), project);
    sc::Document doc;
    std::vector<sc::Issue> issues;
    std::string error;
    JAGE_CHECK(project.load_document("arena", doc, issues, error));
    constexpr std::uint64_t kMesh = 0x5e1fc011de000006ull;
    JAGE_CHECK(pf::write_text(dir.child("assets.manifest.json"),
        R"({"version":1,"default_licence":"CC0","entries":[{"id":"5e1fc011de000006","path":"pad.obj"}]})"));
    JAGE_CHECK(pf::write_text(dir.child("assets/pad.obj"), "v 2 1 2\nv 2 1 8\nv 8 1 2\nf 1 2 3\n"));
    auto& pad = doc.create("pad", {});
    pad.components["Transform"] = Value(Object{});
    pad.components["Collider"] = Value(Object{{"shape", Value("Mesh")}, {"mesh", Value("5e1fc011de000006")}});
    std::vector<std::uint8_t> bytes;
    std::vector<nav::MissingTile> missing;
    bool present = false;
    jage::test::HeldImport held("pad.obj");
    {
        HeldBake writes;
        writes.go_on = true;
        const jage::core::FrameThread frame("bake with pending ground");
        const bool ok = nav::bake_scene_tiles(project, doc, bytes, present, missing, error);
        JAGE_CHECK(!ok && present && error.contains("still importing") && bytes.empty() && writes.held == 0);
    }
    JAGE_CHECK(held.entered());
    held.release();
    const jage::test::HangDeadline wait(15);
    while (!jage::physics::mesh_bound(kMesh) && wait.open()) pf::sleep_ns(1'000'000);
    JAGE_CHECK(jage::physics::mesh_bound(kMesh));
    error.clear();
    JAGE_CHECK(nav::bake_scene_tiles(project, doc, bytes, present, missing, error) && !bytes.empty());
    sc::AssetUsers rest(std::vector<std::uint64_t>{kMesh});
    (void)jage::physics::release_unused_meshes(rest);
}

// The bake's world holds what it reads and no more: its tiles are those of a world that holds the whole scene.
JAGE_TEST(scene, the_bake_reads_every_component_its_tiles_come_from) {
    const jage::test::TempDir dir("navigation-bake-reads", false);
    sc::Project project;
    make_floors(dir.path(), project);
    std::vector<sc::Issue> issues;
    std::string error;
    sc::Document doc;
    JAGE_CHECK(project.load_document("arena", doc, issues, error));
    add_every_form(doc);

    std::vector<std::uint8_t> bytes;
    std::vector<nav::MissingTile> missing;
    bool present = false;
    JAGE_CHECK(nav::bake_scene_tiles(project, doc, bytes, present, missing, error) && present && missing.empty());
    jage::ecs::World whole;
    const sc::Instantiated made = sc::instantiate(doc, whole);
    for (const sc::Issue& i : made.issues) std::printf("    %s\n", i.text().c_str());
    jage::csg::update(whole, true);
    jage::csg::update_combines(whole, true);
    sc::TransformSystem transforms;
    (void)transforms.update(whole);
    jage::physics::sync(whole);
    nav::TileSet set;
    JAGE_CHECK(nav::bake_world_tiles(whole, set, missing, error) && missing.empty());
    const std::vector<std::uint8_t> expected = nav::write_tile_set(set);
    std::printf("    %zu bytes, the same as the whole scene's %d\n", bytes.size(), bytes == expected);
    JAGE_CHECK(made.issues.empty() && !bytes.empty() && bytes == expected);
    jage::physics::release(whole);
    jage::csg::release(whole);
}

namespace {

// Whether the tiles of a scene are baked or come from the project's cache: a bake writes them into it.
struct CountedBakes {
    sc::Project& project;
    HeldBake writes;
    explicit CountedBakes(sc::Project& of) : project(of) { writes.go_on = true; }
    bool baked(const sc::Document& expanded) {
        const int before = writes.held;
        std::vector<std::uint8_t> bytes;
        std::vector<nav::MissingTile> missing;
        std::string why;
        bool present = false;
        const bool ok = nav::bake_scene_tiles(project, expanded, bytes, present, missing, why);
        if (!why.empty()) std::printf("    %s\n", why.c_str());
        JAGE_CHECK(ok && present && missing.empty() && !bytes.empty());
        return writes.held != before;
    }
};

}  // namespace

// Bug: the key of a scene's tiles held the whole document, so the next Play after any edit baked all of them again
JAGE_TEST(scene, an_edit_that_no_tile_comes_from_takes_the_tiles_from_the_cache) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    const jage::test::TempDir dir("navigation-key-keeps", false);
    sc::Project project;
    make_floors(dir.path(), project);
    std::vector<sc::Issue> issues;
    std::string error;
    sc::Document doc, house;
    JAGE_CHECK(project.load_document("arena", doc, issues, error));
    const auto vec = [](double x, double y, double z) { return Value(Array{Value(x), Value(y), Value(z)}); };
    const auto put = [&vec](sc::Document& into, const char* name, const char* type, Object value, sc::LocalId parent = {}) {
        sc::Entity& e = into.create(name, parent);
        e.components["Transform"] = Value(Object{{"position", vec(8, 0, 8)}});
        if (type != nullptr) e.components[type] = Value(std::move(value));
        return e.id;
    };
    const sc::LocalId floor = doc.find_name("floor")->id;
    const sc::LocalId sun = put(doc, "sun", "Light", {{"intensity", Value(1.0)}});
    const sc::LocalId eye = put(doc, "eye", "Camera", {{"fov", Value(60.0)}});
    house.set_prefab(true);
    const sc::LocalId home = put(house, "house", nullptr, {});
    const sc::LocalId wall = put(house, "wall", "Collider", {{"shape", Value("Box")}, {"size", vec(1, 3, 6)}}, home);
    const sc::LocalId lamp = put(house, "lamp", "Light", {{"intensity", Value(1.0)}}, home);
    auto stands = std::make_unique<sc::PrefabInstance>();
    stands->path = "prefabs/house";
    doc.create("home", {}).prefab = std::move(stands);
    const sc::PrefabLoader load = [&house](std::string_view path) -> const sc::Document* { return path == "prefabs/house" ? &house : nullptr; };
    CountedBakes bakes(project);
    const auto baked = [&] {
        sc::Document expanded;
        issues.clear();
        JAGE_CHECK(sc::expand_prefabs(doc, load, expanded, issues) && issues.empty());
        return bakes.baked(expanded);
    };
    JAGE_CHECK(baked() && !baked());
    const std::pair<const char*, std::function<void()>> edits[] = {
        {"a light's colour", [&] { doc.find(sun)->components["Light"].set("color", vec(1, 0.5, 0.2)); }},
        {"a light's place", [&] { doc.find(sun)->components["Transform"].set("position", vec(3, 9, 3)); }},
        {"a name", [&] { doc.find(floor)->name = "ground"; }},
        {"a camera's angle", [&] { doc.find(eye)->components["Transform"].set("rotation", Value(Array{Value(0.0), Value(1.0), Value(0.0), Value(0.0)})); }},
        {"a light more, which moves the ids of the prefab's objects", [&] { (void)put(doc, "moon", "Light", {{"intensity", Value(0.1)}}); }},
        {"a light in the prefab", [&] { house.find(lamp)->components["Light"].set("intensity", Value(4.0)); }},
    };
    for (const auto& [what, make] : edits) {
        make();
        const bool again = baked();
        std::printf("    %s: %s\n", what, again ? "baked" : "from the cache");
        JAGE_CHECK(!again);
    }
    house.find(wall)->components["Collider"].set("size", vec(1, 3, 9));
    JAGE_CHECK(baked());
}

JAGE_TEST(scene, an_edit_of_anything_a_tile_comes_from_bakes_them_again) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    const jage::test::TempDir dir("navigation-key-changes", false);
    sc::Project project;
    make_floors(dir.path(), project);
    std::vector<sc::Issue> issues;
    std::string error;
    sc::Document doc;
    JAGE_CHECK(project.load_document("arena", doc, issues, error));
    add_every_form(doc);
    CountedBakes bakes(project);
    JAGE_CHECK(bakes.baked(doc) && !bakes.baked(doc));
    const auto vec = [](double x, double y, double z) { return Value(Array{Value(x), Value(y), Value(z)}); };
    const auto corner = [](double x, double z) { return Value(Array{Value(x), Value(z)}); };
    struct Edit { const char* object; const char* type; const char* field; Value value; };
    const Edit edits[] = {
        {"house", "Transform", "position", vec(12, 0, 10)},  // the parent of two brushes
        {"hill", "AffineTransform", "matrix", Value(Array{Value(1.0), Value(0.0), Value(0.0), Value(0.0), Value(1.0), Value(0.0), Value(0.0), Value(0.0), Value(1.0), Value(24.0), Value(0.0), Value(50.0)})},  // the parent of a collider
        {"house", "CsgCombine", "collider", Value("Convex")},
        {"hull", "CsgBrush", "size", vec(6, 3, 6)},
        {"rock", "CsgBody", "source", Value(Object{{"size", vec(4, 2, 3)}})},
        {"step", "Collider", "size", vec(6, 0.5, 4)},
        {"crate", "RigidBody", "motion", Value("Static")},
        {"ghost", "NavModifier", "ignore", Value(false)},
        {"mud", "NavModifierVolume", "area", Value(1.0)},
        {"lake", "Water", "size", vec(9, 2, 8)},
        {"lake", "LakeOutline", "points", Value(Array{corner(-4, -4), corner(4, -4), corner(4, 4), corner(-4, 4)})},
        {"river", "Spline", "points", Value(Array{vec(0, 0, 0), vec(8, 0, 0), vec(16, 0, 6)})},
        {"river", "SplineSweep", "end", Value(12.0)},
        {"step", "Enabled", "value", Value(false)},
        {"step", "Enabled", "value", Value(true)},
        {"hill", "Enabled", "value", Value(false)},  // with all below it
        {"hill", "Enabled", "value", Value(true)},
    };
    const auto id = [&doc](const char* name) { return doc.find_name(name)->id; };
    for (const Edit& e : edits) {
        Value& component = doc.find(id(e.object))->components[e.type];
        if (component.is_null()) component = Value(Object{});
        component.set(e.field, e.value);
        const bool again = bakes.baked(doc);
        std::printf("    %s, %s.%s: %s\n", e.object, e.type, e.field, again ? "baked" : "from the cache");
        JAGE_CHECK(again);
    }
    JAGE_CHECK(doc.reparent(id("step"), {}, 0) && bakes.baked(doc));
    doc.singletons()["NavSettings"].set("profiles", Value(Array{Value(Object{{"radius", Value(0.4)}, {"max_water_depth", Value(1.0)}})}));
    JAGE_CHECK(bakes.baked(doc) && !bakes.baked(doc));
    jage::ecs::World all;  // a value that does not load would change the key and no tile
    const sc::Instantiated made = sc::instantiate(doc, all);
    for (const sc::Issue& i : made.issues) std::printf("    %s\n", i.text().c_str());
    JAGE_CHECK(made.issues.empty());
}

// Bug: tiles made before the mesh of a CsgBody was bound were taken again after it, without the body
JAGE_TEST(scene, the_mesh_a_body_is_cut_from_counts_as_it_is_bound) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    const jage::test::TempDir dir("navigation-key-body-mesh", false);
    sc::Project project;
    make_floors(dir.path(), project);
    std::vector<sc::Issue> issues;
    std::string error;
    sc::Document doc;
    JAGE_CHECK(project.load_document("arena", doc, issues, error));
    sc::Entity& rock = doc.create("rock", {});
    rock.components["Transform"] = Value(Object{{"position", Value(Array{Value(24.0), Value(1.0), Value(10.0)})}});
    rock.components["CsgBody"] = Value(Object{{"source", Value(Object{{"kind", Value("Mesh")}, {"mesh", Value("5e1fc011de000008")}})}});
    rock.components["Collider"] = Value(Object{{"shape", Value("Csg")}});
    const auto bind = [&error](double width) {
        jage::csg::Mesh box;
        JAGE_CHECK(jage::csg::Solid::box({width, 2, 4}).to_mesh(box, error) && box.submeshes.size() == 1);
        jage::assets::MeshPrimitive primitive;
        primitive.positions = box.positions;
        primitive.normals = box.normals;
        if (!box.submeshes.empty()) primitive.indices = box.submeshes[0];
        jage::csg::bind_mesh(0x5e1fc011de000008ull, primitive);
    };
    CountedBakes bakes(project);
    JAGE_CHECK(bakes.baked(doc) && !bakes.baked(doc));
    for (const double width : {4.0, 6.0}) {
        bind(width);
        JAGE_CHECK(bakes.baked(doc) && !bakes.baked(doc));
    }
}

// Bug: nothing but a renderer bound the model a CsgBody starts as, so the tiles of `jage build` knew no such body and the editor's did.
JAGE_TEST(scene, the_tiles_know_a_body_of_a_model_that_no_renderer_bound) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    const jage::test::TempDir dir("navigation-model-body", false);
    sc::Project project;
    make_floors(dir.path(), project);
    JAGE_CHECK(jage::platform::write_text(dir.child("assets.manifest.json"), R"({"version":1,"default_licence":"CC0","entries":[{"id":"5e1fc011de000034","path":"wall.obj"}]})"));
    JAGE_CHECK(jage::platform::write_text(dir.child("assets/wall.obj"), jage::test::closed_box_obj(2, 4, 40)));
    std::vector<sc::Issue> issues;
    std::string error;
    sc::Document doc;
    JAGE_CHECK(project.load_document("arena", doc, issues, error));
    sc::Entity& wall = doc.create("wall", {});
    wall.components["Transform"] = Value(Object{{"position", Value(Array{Value(32.0), Value(1.0), Value(32.0)})}});
    for (auto& [type, value] : model_body("5e1fc011de000034")) wall.components[type] = std::move(value);
    const auto tiles = [&] {
        std::vector<std::uint8_t> bytes;
        std::vector<nav::MissingTile> missing;
        bool present = false;
        JAGE_CHECK(nav::bake_scene_tiles(project, doc, bytes, present, missing, error) && present && missing.empty());
        return bytes;
    };
    std::vector<std::uint8_t> built = tiles();
    {
        // as the editor's Play has it: the renderer bound the model it draws
        jage::assets::Database db(dir.path());
        std::vector<jage::assets::MeshPrimitive> primitives;
        jage::core::Sha256 hash;
        JAGE_CHECK(db.open() && jage::assets::load_model_primitives(db, jage::assets::AssetId{0x5e1fc011de000034ull}, primitives, hash, error) && !primitives.empty());
        if (!primitives.empty()) jage::csg::bind_mesh(0x5e1fc011de000034ull, primitives.front());
    }
    const std::vector<std::uint8_t> played = tiles();
    const bool same = built == played;  // before a mesh links the tiles in place
    nav::TileSetView view;
    JAGE_CHECK(nav::view_tile_set(built, view, error) && view.profiles.size() == 1);
    if (view.profiles.empty()) return;
    nav::NavSettings settings;
    settings.profiles.push_back(view.profiles[0].profile);
    const std::unique_ptr<nav::Mesh> m = nav::Mesh::create(settings, 0, 64, error);
    for (const nav::TileView& t : view.profiles[0].tiles) JAGE_CHECK(m->add_tile(t.mesh_data, error));
    Vec3 corners[64];
    const nav::PathResult path = m->find_path(Vec3{20, 0, 32}, Vec3{44, 0, 32}, nav::NavQuery{}, corners);
    float aside = 0;
    for (std::uint32_t i = 0; i < path.corners; ++i) aside = std::max(aside, std::fabs(corners[i].z - 32));
    std::printf("    tiles of the build %zu bytes, of Play %zu, the same %d; the path has %u corners and goes %.1f m aside\n", built.size(), played.size(), same, path.corners, static_cast<double>(aside));
    JAGE_CHECK(same);
    JAGE_CHECK(path.status == nav::NavStatus::Complete && !path.partial && aside > 20);
}

// Bug: a bake's job made the first transform pass of a process and looked the pass's system up in no read scope. A suite of its own: no
// test before it makes a pass.
JAGE_TEST(first_bake, a_job_makes_the_first_transform_pass_while_the_owner_declares_systems) {
    const jage::test::TempDir dir("navigation-first-bake", false);
    const Pool pool(2);
    sc::Project project;
    make_floors(dir.path(), project);
    std::vector<sc::Issue> issues;
    std::string error, why;
    sc::Document doc;
    JAGE_CHECK(project.load_document("arena", doc, issues, error));
    add_every_form(doc);
    jage::schema::set_owner_thread();
    std::atomic<int> unscoped{0};
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        std::printf("    %.*s\n", static_cast<int>(d.message.size()), d.message.data());
        if (d.message.find("outside a read scope") != std::string_view::npos) ++*static_cast<std::atomic<int>*>(user);
    }, &unscoped);
    std::vector<std::uint8_t> bytes;
    std::vector<nav::MissingTile> missing;
    bool present = false, baked = false;
    std::atomic<bool> over{false};
    jage::jobs::JobDesc bake;
    bake.name = "first-bake";
    bake.background = true;
    bake.fn = [&] {
        baked = nav::bake_scene_tiles(project, doc, bytes, present, missing, error);
        over = true;
    };
    jage::jobs::run(std::move(bake));
    static constexpr const char* kSystems[] = {"first-bake-even", "first-bake-odd"};
    int declared = 0;
    for (const jage::test::HangDeadline wait(120); !over && wait.open(); ++declared) {
        jage::schema::SystemType system;
        system.name = kSystems[declared % 2];
        system.subsystem = "navigation";
        system.module = "first-bake";
        JAGE_CHECK(jage::schema::declare_system(std::move(system), why));
        jage::schema::undeclare_system(kSystems[(declared + 1) % 2], "first-bake");
        jage::platform::sleep_ns(1'000'000);
    }
    for (const char* name : kSystems) jage::schema::undeclare_system(name, "first-bake");
    jage::core::set_diagnostic_sink(before, before_user);
    std::printf("    %d systems declared beside the bake, %d reads in no scope, %zu bytes of tiles\n", declared, unscoped.load(), bytes.size());
    JAGE_CHECK(over && declared > 0 && unscoped == 0);
    JAGE_CHECK(baked && present && missing.empty() && !bytes.empty());
}
