// The client package and the client residency (manual 41, "Client packages" and "Client residency").
#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <map>
#include <mutex>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <chrono>
#include <thread>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/core/sha256.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/cloud_ground.hpp"
#include "jage/streaming/far_terrain.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/paths.hpp"
#include "jage/vegetation/vegetation.hpp"
#include "jage/streaming/proxy_package.hpp"
#include "jage/schema/intern.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scene/document.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/streaming/soak.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

// A component both packages of a chunk carry, with many names in a row.
struct StreamingTestNames { jage::schema::StringId names[32]{}; };
JAGE_COMPONENT(StreamingTestNames, 1) { b.internal(); b.client_chunk(); JAGE_FIELD(names); }

namespace sc = jage::scene;
namespace st = jage::streaming;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace e = jage::ecs;

namespace {

sc::WorldGrid grid64() {
    sc::WorldGrid g;
    g.cell = 64;
    g.count_x = g.count_z = 2;
    return g;
}

// a 2 x 2 world of 64 m cells, three chunks of 20 entities and one of 1; in each chunk the first `client` entities carry a client component
bool client_world(const jage::test::TempDir& root, std::uint32_t client, sc::Project& project, std::uint32_t* full = nullptr) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    const std::string& folder = root.path();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{20, 20, 20, 20, 61};
    spec.colliders = sc::Distribution{10, 10, 10, 10, 31};
    sc::WorldReport report;
    std::string error;
    if (!sc::generate_synthetic_world(folder, spec, report, error) || !project.open(folder, error)) { std::printf("  %s\n", error.c_str()); return false; }
    if (full != nullptr) *full = static_cast<std::uint32_t>(std::find(report.entities.begin(), report.entities.end(), 20u) - report.entities.begin());
    for (std::uint32_t k = 0; k < 4; ++k) {
        const std::string dir = scene_dir(project, "world/" + grid64().key_of(k % 2, k / 2));
        sc::Document doc;
        std::vector<sc::Issue> issues;
        if (!doc.load(dir, issues)) return false;
        std::uint32_t n = 0;
        for (const sc::LocalId id : doc.all()) {
            if (n++ >= client) break;
            doc.find(id)->components["StreamingTestClientOnly"] = j::Value(j::Object{{"glow", j::Value(2.0)}});
        }
        if (!doc.save(dir, issues, false)) return false;
    }
    return true;
}

bool bake(const sc::Project& project, std::uint32_t x, std::uint32_t z, std::vector<std::uint8_t>& out, st::ClientStats& stats) {
    std::vector<sc::Issue> issues;
    const bool ok = st::bake_client_chunk(project, scene_dir(project, "world/" + grid64().key_of(x, z)), grid64(), x, z, out, stats, issues);
    for (const sc::Issue& i : issues) std::printf("  %s\n", i.text().c_str());
    return ok;
}

struct Pool {
    explicit Pool(unsigned workers) { jage::jobs::start(workers); }
    ~Pool() { jage::jobs::stop(); }
};

// The renderer's side as a test sees it: ready once `bound`, `hurry` binds at once; a chunk's terrain view kept until its release.
struct FakeAssets {
    bool bound = false;
    std::uint32_t wanted = 0, hurried = 0, released = 0, terrains = 0, terrain_before_want = 0, views_held = 0;
    std::vector<st::ClientTerrain> views;
    std::vector<std::uint8_t> asked;
    st::ChunkAssets table() {
        st::ChunkAssets a;
        a.context = this;
        a.want = [](void* c, std::uint32_t chunk, std::span<const std::uint64_t>) {
            auto* f = static_cast<FakeAssets*>(c);
            ++f->wanted;
            f->terrain_before_want += chunk < f->views.size() && f->views[chunk].head != nullptr ? 1u : 0u;
        };
        a.ready = [](void* c, std::uint32_t) { return static_cast<FakeAssets*>(c)->bound; };
        a.hurry = [](void* c, std::uint32_t) { auto* f = static_cast<FakeAssets*>(c); ++f->hurried; f->bound = true; };
        a.release = [](void* c, std::uint32_t chunk) {
            auto* f = static_cast<FakeAssets*>(c);
            ++f->released;
            if (chunk >= f->views.size() || f->views[chunk].head == nullptr) return;
            // the view still reads what the decode gave it
            const st::ClientTerrain& v = f->views[chunk];
            const std::uint32_t side = v.head->samples + 2 * jage::terrain::kApron;
            f->views_held += v.codes.size() == static_cast<std::size_t>(side) * side && v.quads.size() == static_cast<std::size_t>(v.head->samples + 1) * (v.head->samples + 1) ? 1u : 0u;
            f->views[chunk] = st::ClientTerrain{};
        };
        a.terrain = [](void* c, std::uint32_t chunk, const st::ClientTerrain& view) {
            auto* f = static_cast<FakeAssets*>(c);
            ++f->terrains;
            if (chunk >= f->views.size()) f->views.resize(chunk + 1);
            f->views[chunk] = view;
        };
        return a;
    }
};

struct PathReader {
    std::vector<std::string> paths;
    st::PackageReader reader() {
        st::PackageReader r;
        r.context = this;
        r.read = [](void* c, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& error) {
            const auto& s = *static_cast<const PathReader*>(c);
            if (chunk >= s.paths.size() || !p::read_file(s.paths[chunk], out)) { error = "no package"; return false; }
            return true;
        };
        return r;
    }
};

}  // namespace

JAGE_TEST(client, a_chunk_bakes_its_render_entities_the_same_twice_and_commits_them_owned_by_the_chunk) {
    sc::Project project;
    std::uint32_t k = 0;
    const jage::test::TempDir world_dir("streaming-client-bake", false);
    { const bool held = client_world(world_dir, 5, project, &k); JAGE_CHECK(held); if (!held) return; }
    const std::uint32_t x = k % 2, z = k / 2;
    std::vector<std::uint8_t> a, b;
    st::ClientStats sa, sb;
    JAGE_CHECK(bake(project, x, z, a, sa));
    JAGE_CHECK(bake(project, x, z, b, sb));
    JAGE_CHECK(a == b);
    st::ClientPackage pkg;
    std::string error;
    { const bool held = st::decode_client_package(a, pkg, error); JAGE_CHECK(held); if (!held) return; }
    // the five entities and the ancestors they need; the rest of the chunk stays out
    JAGE_CHECK(pkg.header.rows >= 5 && pkg.header.rows < 20);
    JAGE_CHECK(pkg.header.dropped == 20 - pkg.header.rows);
    JAGE_CHECK(pkg.header.x == x && pkg.header.z == z);
    JAGE_CHECK(pkg.assets.empty());
    e::World world;
    std::vector<e::Entity> rows;
    JAGE_CHECK(st::commit_client_package(world, pkg, rows, error));
    JAGE_CHECK(rows.size() == pkg.header.rows);
    std::uint32_t glowing = 0;
    for (const e::Entity r : rows) {
        JAGE_CHECK(world.alive(r));
        JAGE_CHECK(world.get_read<sc::SceneOwner>(r) != nullptr && world.get_read<sc::SceneOwner>(r)->scene == sc::chunk_owner(k));
        JAGE_CHECK(world.get_read<sc::LocalToWorld>(r) != nullptr);
        // a collider is server state: never in the client's rows
        JAGE_CHECK(!world.has(r, jage::core::fnv1a64("Collider")));
        glowing += world.has(r, jage::core::fnv1a64("StreamingTestClientOnly")) ? 1u : 0u;
    }
    JAGE_CHECK(glowing == 5);
}

JAGE_TEST(client, a_type_of_a_modules_editor_or_server_library_goes_into_no_client_chunk) {
    jage::schema::Type t;
    t.is_component = t.client = true;
    for (const auto place : {jage::schema::LibraryPlace::Everywhere, jage::schema::LibraryPlace::Client, jage::schema::LibraryPlace::Server, jage::schema::LibraryPlace::Editor}) {
        t.place = place;
        JAGE_CHECK(st::is_client_component(t) == (place == jage::schema::LibraryPlace::Everywhere || place == jage::schema::LibraryPlace::Client));
    }
}

JAGE_TEST(client, a_damaged_client_package_is_refused) {
    sc::Project project;
    std::uint32_t k = 0;
    const jage::test::TempDir world_dir("streaming-client-damage", false);
    { const bool held = client_world(world_dir, 3, project, &k); JAGE_CHECK(held); if (!held) return; }
    std::vector<std::uint8_t> bytes;
    st::ClientStats stats;
    { const bool held = bake(project, k % 2, k / 2, bytes, stats); JAGE_CHECK(held); if (!held) return; }
    st::ClientPackage pkg;
    std::string error;
    std::vector<std::uint8_t> magic = bytes;
    magic[0] = 'X';
    JAGE_CHECK(!st::decode_client_package(magic, pkg, error) && !error.empty());
    std::vector<std::uint8_t> cut(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(bytes.size() / 2));
    error.clear();
    JAGE_CHECK(!st::decode_client_package(cut, pkg, error) && !error.empty());
}

JAGE_TEST(client, the_client_ring_holds_the_servers_interest_or_the_start_is_refused) {
    JAGE_CHECK(st::cells_for_radius(400, 512) == 1);
    JAGE_CHECK(st::cells_for_radius(512, 512) == 1);
    JAGE_CHECK(st::cells_for_radius(600, 512) == 2);
    std::string error;
    JAGE_CHECK(st::client_ring_covers_interest(1, 512, 400, 0, error));
    JAGE_CHECK(!st::client_ring_covers_interest(1, 512, 600, 0, error) && error.find("2") != std::string::npos);
    error.clear();
    JAGE_CHECK(st::client_ring_covers_interest(2, 512, 600, 0, error));
    // a world with doors: the server's interest crosses a door from every cell of its square, so a large-world game's 104 m needs two hops
    JAGE_CHECK(!st::client_ring_covers_interest(1, 512, 104, 1, error) && error.find("door hops") != std::string::npos);
    error.clear();
    JAGE_CHECK(st::client_ring_covers_interest(2, 512, 104, 1, error));
    // a cell of 1e-300 m is finite with a finite inverse: the cell count saturates and no ring holds it
    JAGE_CHECK(st::cells_for_radius(104, 1e-300) == std::numeric_limits<std::int32_t>::max());
    JAGE_CHECK(!st::client_ring_covers_interest(std::numeric_limits<std::int32_t>::max(), 1e-300, 104, 1, error));
}

JAGE_TEST(client, an_unchanged_start_keeps_the_files_of_the_world_and_a_changed_chunk_replaces_its_records) {
    const Pool pool(0);
    jage::physics::link_physics_components();
    st::link_streaming_components();
    const jage::test::TempDir dir("streaming-warm-start", false);
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{1, 1, 1, 1, 4};
    spec.colliders = spec.entities;
    spec.terrain = 17;
    sc::WorldReport report;
    sc::Project project;
    std::string error;
    if (!sc::generate_synthetic_world(dir.path(), spec, report, error) || !project.open(dir.path(), error)) {
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    const auto files = [](const std::string& folder) {
        std::vector<std::string> dirs{folder};
        std::map<std::string, std::int64_t> times;
        while (!dirs.empty()) {
            std::string path = std::move(dirs.back());
            dirs.pop_back();
            std::vector<p::FileInfo> entries;
            JAGE_CHECK(p::list_directory(path, entries));
            for (const auto& file : entries) {
                if (file.directory) dirs.push_back(p::join(path, file.name));
                else if (file.name != "pack.lock") times.emplace(p::join(path, file.name), file.modified_ns);
            }
        }
        return times;
    };
    const std::int64_t hour = 3'600'000'000'000;
    const std::int64_t old = p::wall_ns() - hour;
    const auto stamp_sources = [&](std::int64_t time) {
        for (const auto& file : files(scene_dir(project, "world"))) JAGE_CHECK(p::set_modified_time(file.first, time));
    };
    st::PackResult packed;
    const auto pack = [&] {
        const bool ok = st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok);
        return ok;
    };
    stamp_sources(p::wall_ns() + hour);
    if (!pack()) return;
    const std::string cache(p::parent_path(packed.index));
    const std::string state = st::default_index_path(project, "world") + ".state";
    const std::string keys = p::join(cache, "client.keys"), proxy = p::join(cache, "proxy.keys");
    const auto check_start = [&](const char* stamps) {
        for (const auto& path : {state, state + ".tiles", keys, proxy, packed.index}) JAGE_CHECK(p::set_modified_time(path, old));
        const auto before = files(cache);
        if (!pack()) return;
        const auto after = files(cache);
        std::size_t changed = 0;
        for (const auto& [path, time] : before) if (!after.contains(path) || after.at(path) != time) ++changed;
        std::printf("    warm start: %s stamps, %zu files, %zu rewritten, %u baked, %u reused\n", stamps, before.size(), changed, packed.baked, packed.reused);
        JAGE_CHECK(before == after && packed.baked == 0 && packed.reused == 4);
    };
    check_start("fresh");
    const auto unsettled = files(cache);
    stamp_sources(old);
    if (!pack()) return;
    JAGE_CHECK(packed.reused == 4 && files(cache).at(state) != unsettled.at(state));
    check_start("settled");
    st::BuildOptions options;
    options.state = state;
    st::BuildResult warm;
    JAGE_CHECK(st::build_world_index(project, "world", options, warm, error) && warm.hashed == 0 && warm.terrain_reused);
    const auto before_edit = files(cache);
    const std::string chunk = scene_dir(project, "world/000_000");
    sc::Document doc;
    std::vector<sc::Issue> issues;
    if (!doc.load(chunk, issues) || doc.roots().empty()) { JAGE_CHECK(false); return; }
    doc.find(doc.roots().front())->name = "Edited name";
    JAGE_CHECK(doc.save(chunk, issues, false));
    for (const auto& file : files(chunk)) JAGE_CHECK(p::set_modified_time(file.first, old - hour));
    if (!pack()) return;
    const auto edited = files(cache);
    std::printf("    warm start: settled hashed=%u terrain_reused=%d, edit baked=%u reused=%u\n", warm.hashed, warm.terrain_reused ? 1 : 0, packed.baked, packed.reused);
    JAGE_CHECK(packed.baked == 1 && packed.reused == 3 && edited.at(keys) != before_edit.at(keys) && edited.at(state) != before_edit.at(state));
    std::vector<std::uint8_t> good_state, repaired;
    JAGE_CHECK(p::read_file(state, good_state));
    JAGE_CHECK(p::write_text(packed.index, "bad") && p::remove_file(proxy) && p::write_text(state, "bad") && p::remove_file(keys));
    if (!pack()) return;
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::read(packed.index, index, error) && p::exists(proxy) && p::exists(keys));
    JAGE_CHECK(p::read_file(state, repaired) && repaired == good_state);
    if (!pack()) return;
    std::printf("    warm start: after repair baked=%u reused=%u\n", packed.baked, packed.reused);
    JAGE_CHECK(packed.baked == 0 && packed.reused == 4);
}

JAGE_TEST(client, a_pack_reuses_what_did_not_change_and_names_its_packages_in_the_index) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-pack", false);
    JAGE_CHECK(client_world(world_dir, 4, project));
    st::PackResult first, second;
    std::string error;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, first, error));
    { const bool held = first.chunks == 4 && first.baked == 4 && first.reused == 0; JAGE_CHECK(held); if (!held) return; }
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, second, error));
    JAGE_CHECK(second.baked == 0 && second.reused == 4 && second.bytes == first.bytes);
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::read(first.index, index, error));
    JAGE_CHECK(index.has_target(st::PackageTarget::Client) && !index.has_target(st::PackageTarget::Server));
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) {
        const st::PackageEntry* pe = index.package(st::PackageTarget::Client, c);
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(pe != nullptr && p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Client, index.name(c)), bytes));
        JAGE_CHECK(pe->stored == bytes.size() && std::memcmp(pe->sha256, jage::core::sha256(bytes).bytes.data(), 32) == 0);
    }
}

// Bug: the commit hashed the text of every name of a chunk and took the intern table's lock for each, on the frame thread.
JAGE_TEST(client, a_commit_takes_no_lock_for_each_name_of_its_rows) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-names", false);
    std::uint32_t full = 0;
    JAGE_CHECK(client_world(world_dir, 4, project, &full));
    const std::string dir = scene_dir(project, "world/" + grid64().key_of(full % 2, full / 2));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(dir, issues));
    std::size_t said = 0;
    for (const sc::LocalId id : doc.all()) {
        j::Array names;
        for (int i = 0; i < 32; ++i) names.push_back(j::Value("name-" + std::to_string(said++)));
        doc.find(id)->components["StreamingTestNames"] = j::Value(j::Object{{"names", j::Value(std::move(names))}});
    }
    JAGE_CHECK(said == 640 && doc.save(dir, issues, false));
    for (const st::PackageTarget target : {st::PackageTarget::Client, st::PackageTarget::Server}) {
        const bool client = target == st::PackageTarget::Client;
        st::PackResult packed;
        std::string error;
        JAGE_CHECK(st::pack_world(project, "world", target, 2, packed, error));
        st::WorldIndex index;
        JAGE_CHECK(st::WorldIndex::read(packed.index, index, error));
        PathReader files;
        for (std::uint32_t c = 0; c < index.chunk_count(); ++c) files.paths.push_back(st::packed_package_path(project, "world", target, index.name(c)));
        FakeAssets assets;
        assets.bound = true;
        e::World world;
        st::Residency residency;
        if (client) residency.set_chunk_assets(assets.table());
        st::ResidencyProfile profile = client ? st::ResidencyProfile::client() : st::ResidencyProfile::server();
        profile.late = st::LatePolicy::Wait;
        profile.lead_ticks = 5;
        JAGE_CHECK(residency.attach(world, index, files.reader(), profile, error));
        const e::Entity source = world.create<sc::Transform, st::StreamingSource>();
        world.get<sc::Transform>(source)->position = {32, 0, 32};
        sc::TransformSystem transforms;
        (void)transforms.update(world);
        residency.update(world, 0);
        const jage::test::HangDeadline deadline;
        while (residency.pending_loads() != 0 && deadline.open()) { residency.update(world, 0); p::sleep_ns(1'000'000); }
        JAGE_CHECK(residency.pending_loads() == 0 && residency.counters().activations == 0);
        const std::uint64_t before = jage::schema::intern_locks();
        for (std::uint64_t tick = 1; tick < 12; ++tick) { residency.update(world, tick); residency.commit(world, tick); }
        const std::uint64_t locks = jage::schema::intern_locks() - before;
        std::size_t read = 0;
        e::QueryDesc named;
        named.all = {e::type_id<StreamingTestNames>()};
        e::Query query(world, named);
        for (e::ChunkView& v : query.chunks())
            for (const StreamingTestNames& row : v.get_read<StreamingTestNames>())
                for (const jage::schema::StringId id : row.names) read += jage::schema::intern_text(id).starts_with("name-") ? 1u : 0u;
        std::printf("    %s: %zu names, %llu locks on the frame thread\n", client ? "client" : "server", read, static_cast<unsigned long long>(locks));
        JAGE_CHECK(residency.counters().activations == 4 && read == said && locks < said / 16);
    }
}

JAGE_TEST(client, a_chunk_activates_only_with_its_assets_bound_and_a_late_one_binds_on_the_frame_thread) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-residency", false);
    JAGE_CHECK(client_world(world_dir, 4, project));
    st::PackResult packed;
    std::string error;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error));
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::read(packed.index, index, error));
    PathReader files;
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) files.paths.push_back(st::packed_package_path(project, "world", st::PackageTarget::Client, index.name(c)));
    FakeAssets assets;
    e::World world;
    st::Residency residency;
    residency.set_chunk_assets(assets.table());
    st::ResidencyProfile profile = st::ResidencyProfile::client();
    profile.late = st::LatePolicy::Wait;  // the tick is the clock here
    profile.lead_ticks = 5;
    JAGE_CHECK(residency.attach(world, index, files.reader(), profile, error));
    const e::Entity source = world.create<sc::Transform, st::StreamingSource>();
    world.get<st::StreamingSource>(source)->linger_s = 0;
    world.get<sc::Transform>(source)->position = {32, 0, 32};
    sc::TransformSystem transforms;
    (void)transforms.update(world);
    residency.update(world, 0);
    // every package read and decoded, the assets not bound: the chunks stay Loading
    const std::int64_t t0 = p::monotonic_ns();
    while (residency.pending_assets() < 4 && p::monotonic_ns() - t0 < 10'000'000'000LL) { residency.update(world, 0); p::sleep_ns(1'000'000); }
    JAGE_CHECK(residency.pending_assets() == 4 && assets.wanted == 4);
    JAGE_CHECK(!residency.resident(source));
    for (std::uint32_t c = 0; c < 4; ++c) JAGE_CHECK(residency.state(c) == st::ChunkState::Loading);
    for (std::uint64_t tick = 1; tick < 5; ++tick) { residency.update(world, tick); residency.commit(world, tick); }
    JAGE_CHECK(residency.counters().activations == 0);
    // the first activation is due at the lead: its assets bind on the frame thread and the tick counts as late
    residency.update(world, 5);
    residency.commit(world, 5);
    JAGE_CHECK(assets.hurried == 1 && residency.counters().late == 1 && residency.counters().activations == 1);
    for (std::uint64_t tick = 6; tick < 12; ++tick) { residency.update(world, tick); residency.commit(world, tick); }
    JAGE_CHECK(residency.counters().activations == 4 && residency.counters().late == 1 && residency.pending_assets() == 0);
    JAGE_CHECK(residency.resident(source));
    // far away: every chunk deactivates and unloads, each releasing its assets once
    world.get<sc::Transform>(source)->position = {5000, 0, 5000};
    (void)transforms.update(world);
    JAGE_CHECK(!residency.resident(source));
    for (std::uint64_t tick = 12; tick < 80; ++tick) { residency.update(world, tick); residency.commit(world, tick); }
    JAGE_CHECK(residency.counters().unloads == 4 && assets.released == 4);
}

namespace {
// What a walk over four chunks leaves: the activated units, every row's place by its stable id, and the worst commit on the way.
struct Walked {
    std::vector<std::uint32_t> activated;
    std::map<std::uint64_t, std::array<float, 3>> rows;
    std::int64_t longest_ns = 0;
    std::uint32_t hurried = 0, pending_most = 0;
    std::uint64_t late = 0, failures = 0;
};
Walked walk_with(const sc::Project& project, const st::WorldIndex& index, st::LatePolicy late, std::int64_t read_delay_ns, std::uint64_t bound_at) {
    Walked out;
    PathReader files;
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) files.paths.push_back(st::packed_package_path(project, "world", st::PackageTarget::Client, index.name(c)));
    FakeAssets assets;
    e::World world;
    st::Residency residency;
    residency.set_chunk_assets(assets.table());
    residency.set_read_delay_ns(read_delay_ns);
    st::ResidencyProfile profile = st::ResidencyProfile::client();
    profile.late = late;
    profile.lead_ticks = 5;
    std::string error;
    JAGE_CHECK(residency.attach(world, index, files.reader(), profile, error));
    const e::Entity source = world.create<sc::Transform, st::StreamingSource>();
    world.get<st::StreamingSource>(source)->linger_s = 0;
    sc::TransformSystem transforms;
    std::uint64_t tick = 0;
    const auto step = [&] {
        assets.bound = tick >= bound_at;
        const std::int64_t t0 = p::monotonic_ns();
        residency.update(world, tick);
        residency.commit(world, tick);
        out.longest_ns = std::max(out.longest_ns, p::monotonic_ns() - t0);
        out.pending_most = std::max(out.pending_most, residency.counters().pending);
        ++tick;
        p::sleep_ns(1'000'000);
    };
    while (tick < 40) {
        world.get<sc::Transform>(source)->position = {static_cast<float>(32 + tick), 0, 32};
        (void)transforms.update(world);
        step();
    }
    const std::int64_t t0 = p::monotonic_ns();
    while ((!residency.settled() || residency.counters().activated < 4) && p::monotonic_ns() - t0 < 30'000'000'000LL) step();
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) if (residency.state(c) == st::ChunkState::Activated) out.activated.push_back(c);
    (void)transforms.update(world);
    e::Query q(world, e::QueryDesc{{e::type_id<e::StableId>(), e::type_id<sc::LocalToWorld>()}, {}, {}, {}, true});
    for (e::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const auto at = v.get_read<sc::LocalToWorld>()[r].position();
            out.rows[v.get_read<e::StableId>()[r].value] = {at.x, at.y, at.z};
        }
    out.late = residency.counters().late;
    out.failures = residency.counters().failures;
    out.hurried = assets.hurried;
    return out;
}
}  // namespace

// Slow reads and assets that bind late hold no commit under Pend: the chunks stay pending, and the walk ends with the world a waiting run has.
JAGE_TEST(client, late_chunks_stay_pending_hold_no_commit_and_leave_the_same_world) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-pend", false);
    JAGE_CHECK(client_world(world_dir, 4, project));
    st::PackResult packed;
    std::string error;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error));
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::read(packed.index, index, error));
    constexpr std::int64_t kSlowRead = 150'000'000;
    const Walked waits = walk_with(project, index, st::LatePolicy::Wait, kSlowRead, ~std::uint64_t{0});
    const Walked pends = walk_with(project, index, st::LatePolicy::Pend, kSlowRead, 60);
    std::printf("    longest commit %.1f ms waiting, %.1f ms pending, at most %u chunks pending, %zu rows\n", static_cast<double>(waits.longest_ns) / 1e6, static_cast<double>(pends.longest_ns) / 1e6, pends.pending_most, pends.rows.size());
    JAGE_CHECK(waits.longest_ns > 100'000'000 && waits.hurried > 0);
    JAGE_CHECK(pends.longest_ns < 100'000'000 && pends.hurried == 0 && pends.pending_most > 0 && pends.late > 0 && pends.failures == 0);
    JAGE_CHECK(pends.activated.size() == 4 && pends.activated == waits.activated && !pends.rows.empty() && pends.rows == waits.rows);
}

namespace {

// A chunk's far-field folder as `jage hlod bake` leaves it: index.json naming the chunk directory's digest and two cell files.
bool write_proxy_folder(const std::string& folder, const jage::core::Sha256& digest, std::uint8_t fill) {
    (void)p::remove_directory(folder);
    if (!p::create_directories(folder)) return false;
    const std::string index = R"({"format": "jage-hlod-index", "version": 1, "chunk": ")" + digest.hex() + R"(", "cells": [{"x": 1, "z": 0, "file": "c1_0.jagehlod"}, {"x": 0, "z": 0, "file": "c0_0.jagehlod"}]})";
    return p::write_text(p::join(folder, "index.json"), index) && p::write_file(p::join(folder, "c0_0.jagehlod"), std::vector<std::uint8_t>(40, fill)) &&
           p::write_file(p::join(folder, "c1_0.jagehlod"), std::vector<std::uint8_t>(24, static_cast<std::uint8_t>(fill + 1)));
}

// The asset side of the far ring as a test sees it: what was handed, bound, dropped, and the draw state per chunk with its tick.
struct FakeProxies {
    FakeAssets* assets = nullptr;
    e::World* world = nullptr;
    st::Residency* residency = nullptr;
    std::vector<std::uint32_t> handed, dropped, hurried;
    bool bound = true;
    std::uint64_t tick = 0;
    struct Change { std::uint32_t chunk = 0; bool sources = false; std::uint64_t tick = 0; bool rows_as_drawn = false; std::size_t rows = 0; };
    std::vector<Change> switches;
    st::ChunkAssets table() {
        st::ChunkAssets a = assets->table();
        a.context = this;
        a.want = [](void* c, std::uint32_t, std::span<const std::uint64_t>) { ++static_cast<FakeProxies*>(c)->assets->wanted; };
        a.ready = [](void* c, std::uint32_t) { return static_cast<FakeProxies*>(c)->assets->bound; };
        a.hurry = [](void* c, std::uint32_t) { auto* f = static_cast<FakeProxies*>(c); ++f->assets->hurried; f->assets->bound = true; };
        a.release = [](void* c, std::uint32_t) { ++static_cast<FakeProxies*>(c)->assets->released; };
        a.proxies = [](void* c, std::uint32_t chunk, std::vector<std::uint8_t>& package, const st::ProxyPackage& view) {
            auto* f = static_cast<FakeProxies*>(c);
            if (view.cells() == 2 && !package.empty()) f->handed.push_back(chunk);
            package.clear();
        };
        a.proxies_ready = [](void* c, std::uint32_t) { return static_cast<FakeProxies*>(c)->bound; };
        a.hurry_proxies = [](void* c, std::uint32_t chunk) { auto* f = static_cast<FakeProxies*>(c); f->hurried.push_back(chunk); f->bound = true; };
        a.drop_proxies = [](void* c, std::uint32_t chunk) { static_cast<FakeProxies*>(c)->dropped.push_back(chunk); };
        a.sources_drawn = [](void* c, std::uint32_t chunk, bool drawn) {
            auto* f = static_cast<FakeProxies*>(c);
            // what the world shows at the switch: every row of the chunk enabled when its sources draw, none when its proxy does
            const std::span<const e::Entity> rows = f->residency->rows(chunk);
            bool all = !rows.empty(), none = true;
            for (const e::Entity r : rows) { all = all && f->world->enabled(r); none = none && !f->world->enabled(r); }
            f->switches.push_back(Change{chunk, drawn, f->tick, drawn ? all : none, rows.size()});
        };
        return a;
    }
};

struct ProxyRun {
    std::vector<std::uint32_t> handed, dropped, hurried;
    std::vector<FakeProxies::Change> switches;
    st::ResidencyCounters counters;
    std::string sequence;
};

// A client residency with a far ring of one cell and no margin over the 2 x 2 world: the source in chunk (0, 0), then in (1, 1)
bool run_far_ring(const sc::Project& project, const st::WorldIndex& index, bool bound, std::int64_t read_delay_ns, ProxyRun& out, std::string& error) {
    PathReader files;
    std::vector<std::string> proxies;
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) {
        files.paths.push_back(st::packed_package_path(project, "world", st::PackageTarget::Client, index.name(c)));
        proxies.push_back(st::packed_package_path(project, "world", st::PackageTarget::Proxy, index.name(c)));
    }
    st::PackageReader reader = files.reader();
    struct Both { PathReader* files; std::vector<std::string>* proxies; } both{&files, &proxies};
    reader.context = &both;
    reader.read = [](void* c, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& err) {
        const auto& b = *static_cast<const Both*>(c);
        if (!p::read_file(b.files->paths[chunk], out)) { err = "no package"; return false; }
        return true;
    };
    reader.read_proxy = [](void* c, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& err) {
        const auto& b = *static_cast<const Both*>(c);
        if (!p::read_file((*b.proxies)[chunk], out)) { err = "no proxy package"; return false; }
        return true;
    };
    FakeAssets assets;
    assets.bound = true;
    e::World world;
    st::Residency residency;
    FakeProxies fp;
    fp.assets = &assets;
    fp.world = &world;
    fp.residency = &residency;
    fp.bound = bound;
    residency.set_chunk_assets(fp.table());
    residency.set_read_delay_ns(read_delay_ns);
    st::ResidencyProfile profile = st::ResidencyProfile::client();
    profile.late = st::LatePolicy::Wait;  // the tick is the clock here
    profile.lead_ticks = 5;
    profile.margin = 0;
    profile.proxy_radius = 1;
    if (!residency.attach(world, index, reader, profile, error)) return false;
    const e::Entity source = world.create<sc::Transform, st::StreamingSource>();
    st::StreamingSource* s = world.get<st::StreamingSource>(source);
    s->activate_radius = 0;
    s->load_radius = 0;
    s->linger_s = 0;
    world.get<sc::Transform>(source)->position = {32, 0, 32};
    sc::TransformSystem transforms;
    (void)transforms.update(world);
    for (std::uint64_t tick = 0; tick < 200; ++tick) {
        if (tick == 100) { world.get<sc::Transform>(source)->position = {96, 0, 96}; (void)transforms.update(world); }
        fp.tick = tick;
        residency.update(world, tick);
        residency.commit(world, tick);
        // the reads come back between ticks
        const std::int64_t t0 = p::monotonic_ns();
        while (!residency.settled() && residency.pending_proxies() != 0 && p::monotonic_ns() - t0 < 2'000'000'000LL && tick < 90) { p::sleep_ns(200'000); residency.update(world, tick); }
    }
    out.handed = fp.handed;
    out.dropped = fp.dropped;
    out.hurried = fp.hurried;
    out.switches = fp.switches;
    out.counters = residency.counters();
    out.sequence = residency.sequence_hash().hex();
    return true;
}

}  // namespace

JAGE_TEST(client, a_proxy_folder_packs_the_same_twice_against_its_chunk_digest_and_its_container_is_checked) {
    const jage::test::TempDir folder_tmp_2("streaming-proxy-folder", false);
    const std::string& folder = folder_tmp_2.path();
    jage::core::Sha256 digest, other;
    digest.bytes[0] = 7;
    other.bytes[0] = 8;
    JAGE_CHECK(write_proxy_folder(folder, digest, 3));
    std::vector<std::uint8_t> a, b;
    st::ProxyFolderState state = st::ProxyFolderState::Absent;
    std::string error;
    JAGE_CHECK(st::pack_proxy_package(folder, 4, 5, digest, a, state, error) && state == st::ProxyFolderState::Packed);
    JAGE_CHECK(st::pack_proxy_package(folder, 4, 5, digest, b, state, error) && a == b);
    st::ProxyPackage view;
    { const bool held = st::decode_proxy_package(a, view, error); JAGE_CHECK(held); if (!held) return; }
    // the index first, then the cells by x and z, each file's bytes as written
    JAGE_CHECK(view.x == 4 && view.z == 5 && view.chunk == digest && view.cells() == 2);
    JAGE_CHECK(view.files[0].kind == st::ProxyFileKind::Index && view.files[1].x == 0 && view.files[2].x == 1);
    JAGE_CHECK(view.files[1].bytes.size() == 40 && view.files[1].bytes[0] == 3 && view.files[2].bytes.size() == 24 && view.files[2].bytes[0] == 4);
    // baked from other files: stale and nothing packed; no index: absent
    std::vector<std::uint8_t> none;
    JAGE_CHECK(st::pack_proxy_package(folder, 4, 5, other, none, state, error) && state == st::ProxyFolderState::Stale && none.empty());
    JAGE_CHECK(st::pack_proxy_package(folder + "-missing", 4, 5, digest, none, state, error) && state == st::ProxyFolderState::Absent);
    // a cell file the index does not name is refused, naming it
    JAGE_CHECK(p::write_file(p::join(folder, "c9_9.jagehlod"), std::vector<std::uint8_t>(8, 1)));
    error.clear();
    JAGE_CHECK(!st::pack_proxy_package(folder, 4, 5, digest, none, state, error) && error.find("c9_9.jagehlod") != std::string::npos);
    // a table entry pointing past the end, and a cell out of order, are refused
    std::vector<std::uint8_t> damaged = a;
    damaged[st::kProxyHeaderBytes + st::kProxyEntryBytes + 16] = 0xFF;
    damaged[st::kProxyHeaderBytes + st::kProxyEntryBytes + 22] = 0x7F;
    JAGE_CHECK(!st::decode_proxy_package(damaged, view, error));
    damaged = a;
    damaged[st::kProxyHeaderBytes + 2 * st::kProxyEntryBytes + 4] = 0xFF;
    damaged[st::kProxyHeaderBytes + 2 * st::kProxyEntryBytes + 7] = 0xFF;
    JAGE_CHECK(!st::decode_proxy_package(damaged, view, error) && error.find("ordered") != std::string::npos);
    (void)p::remove_directory(folder);
}

JAGE_TEST(client, the_far_ring_loads_proxies_and_switches_a_chunk_in_the_tick_its_rows_come_and_go) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-far", false);
    JAGE_CHECK(client_world(world_dir, 4, project));
    // every chunk's far-field folder baked from its current files; the client pack adds the proxy packages and names them in the index
    for (std::uint32_t k = 0; k < 4; ++k) {
        const std::string key = grid64().key_of(k % 2, k / 2);
        JAGE_CHECK(write_proxy_folder(st::proxy_folder(project, "world", key), sc::directory_digest(scene_dir(project, "world/" + key)), static_cast<std::uint8_t>(k)));
    }
    st::PackResult packed, again;
    std::string error;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error));
    JAGE_CHECK(packed.proxies == 4 && packed.proxies_packed == 4 && packed.proxies_stale == 0);
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, again, error) && again.proxies_reused == 4 && again.proxy_bytes == packed.proxy_bytes);
    {
        // a proxy package other bytes replaced is packed again, as a client package is
        const std::string replaced = st::packed_package_path(project, "world", st::PackageTarget::Proxy, "001_000");
        std::vector<std::uint8_t> good, bytes;
        JAGE_CHECK(p::read_file(replaced, good) && !good.empty());
        bytes = good;
        bytes.back() ^= 1;
        JAGE_CHECK(p::write_file(replaced, bytes) && st::pack_world(project, "world", st::PackageTarget::Client, 2, again, error));
        JAGE_CHECK(again.proxies_packed == 1 && again.proxies_reused == 3 && p::read_file(replaced, bytes) && bytes == good);
    }
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::read(packed.index, index, error) && index.has_target(st::PackageTarget::Proxy));
    ProxyRun run, late, delayed;
    { const bool held = run_far_ring(project, index, true, 0, run, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    // the ring of one cell holds all four chunks' proxies; only (0, 0) and then (1, 1) activate
    JAGE_CHECK(run.counters.proxy_loads == 4 && run.handed.size() == 4 && run.counters.proxy_late == 0 && run.counters.proxy_failures == 0);
    const std::uint32_t first = index.cell_of(32, 32), second = index.cell_of(96, 96);
    std::vector<FakeProxies::Change> want{{first, true, 5, true, 0}, {first, false, 100, true, 0}, {second, true, 105, true, 0}};
    JAGE_CHECK(run.switches.size() == 3);
    for (std::size_t i = 0; i < std::min(run.switches.size(), want.size()); ++i) {
        const FakeProxies::Change& s = run.switches[i];
        std::printf("    switch %zu: chunk %u %s at tick %llu, %zu rows %s\n", i, s.chunk, s.sources ? "sources" : "proxy", static_cast<unsigned long long>(s.tick), s.rows, s.rows_as_drawn ? "shown as drawn" : "NOT shown as drawn");
        JAGE_CHECK(s.chunk == want[i].chunk && s.sources == want[i].sources && s.tick == want[i].tick && s.rows_as_drawn && s.rows > 0);
    }
    // a proxy not bound when its chunk leaves: bound on the frame thread at that tick, counted late, the same transitions
    { const bool held = run_far_ring(project, index, false, 0, late, error); JAGE_CHECK(held); if (!held) return; }
    JAGE_CHECK(late.hurried.size() == 1 && late.hurried.front() == first && late.counters.proxy_late == 1 && late.sequence == run.sequence);
    { const bool held = run_far_ring(project, index, true, 3'000'000, delayed, error); JAGE_CHECK(held); if (!held) return; }
    JAGE_CHECK(delayed.sequence == run.sequence && delayed.counters.proxy_loads == 4);
    // a chunk whose bake names other files is left without a proxy, and the pack names it
    const std::string key = std::string(index.name(first));
    jage::core::Sha256 other;
    other.bytes[5] = 1;
    JAGE_CHECK(write_proxy_folder(st::proxy_folder(project, "world", key), other, 9));
    st::PackResult stale;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, stale, error));
    JAGE_CHECK(stale.proxies == 3 && stale.proxies_stale == 1 && stale.stale.size() == 1 && stale.stale.front() == key);
    st::WorldIndex after;
    JAGE_CHECK(st::WorldIndex::read(stale.index, after, error) && after.package(st::PackageTarget::Proxy, first) != nullptr && !after.package(st::PackageTarget::Proxy, first)->present());
}

JAGE_TEST(client, a_client_package_carries_the_static_colliders_the_server_bakes) {
    sc::Project project;
    std::uint32_t k = 0;
    const jage::test::TempDir world_dir("streaming-client-statics", false);
    { const bool held = client_world(world_dir, 5, project, &k); JAGE_CHECK(held); if (!held) return; }
    std::vector<std::uint8_t> client, server;
    st::ClientStats cs;
    { const bool held = bake(project, k % 2, k / 2, client, cs); JAGE_CHECK(held); if (!held) return; }
    st::PackageStats ss;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(st::bake_server_chunk(project, scene_dir(project, "world/" + grid64().key_of(k % 2, k / 2)), grid64(), k % 2, k / 2, server, ss, issues));
    st::ClientPackage pkg;
    st::ServerPackage full;
    std::string error;
    { const bool held = st::decode_client_package(client, pkg, error) && st::decode_server_package(server, full, error); JAGE_CHECK(held); if (!held) return; }
    { const bool held = !pkg.statics.empty(); JAGE_CHECK(held); if (!held) return; }
    // the statics alone, aligned as a read gives them
    const std::vector<std::uint8_t> copy(pkg.statics.begin(), pkg.statics.end());
    st::ServerPackage ground;
    { const bool held = st::decode_server_package(copy, ground, error); JAGE_CHECK(held); if (!held) return; }
    // the server's static records, byte for byte, and none of its rows
    JAGE_CHECK(cs.statics == 10 && ground.header.statics == full.header.statics && ground.header.rows == 0);
    JAGE_CHECK(ground.statics.size() == full.statics.size() && std::memcmp(ground.statics.data(), full.statics.data(), full.statics.size_bytes()) == 0);
}

namespace {
// A 2 x 2 world whose chunk `k` holds one instance of a prefab: a static box with a component of the game, `type`, whose code may not be loaded.
bool game_prefab_world(const jage::test::TempDir& root, const char* type, sc::Project& project, std::uint32_t& k) {
    if (!client_world(root, 5, project, &k)) return false;
    std::string error;
    std::vector<sc::Issue> issues;
    sc::Document prefab, chunk;
    prefab.set_kind(sc::DocumentKind::Prefab);
    sc::Entity& crate = prefab.create("Crate", {});
    crate.components["Transform"] = j::Value(j::Object{});
    crate.components["Collider"] = j::Value(j::Object{});
    crate.components[type] = j::Value(j::Object{{"value", j::Value(1.0)}});
    const std::string dir = scene_dir(project, "world/" + grid64().key_of(k % 2, k / 2));
    if (!project.add_document("crate", "prefab", false, false, &error) || !project.save_document("crate", prefab, issues, error) || !project.save(error) || !chunk.load(dir, issues)) { std::printf("  %s\n", error.c_str()); return false; }
    sc::Entity& placed = chunk.create("Placed", {});
    const double x = 64.0 * (k % 2) + 32, z = 64.0 * (k / 2) + 32;
    placed.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(x), j::Value(2.0), j::Value(z)})}});
    placed.prefab = std::make_unique<sc::PrefabInstance>();
    placed.prefab->path = "prefabs/crate";
    return chunk.save(dir, issues, false);
}
}  // namespace

// Both targets decide alike what is a static collider, with the game's code loaded and, as jage build runs, without: a component nobody
// registered is no state, so the built client keeps every collider the built server has.
struct StreamingTestHarvest { float value = 0; };
JAGE_TEST(client, a_prefab_with_a_game_component_gives_client_and_server_the_same_static_colliders) {
    sc::Project project;
    std::uint32_t k = 0;
    const jage::test::TempDir world_dir("streaming-client-game-prefab", false);
    { const bool held = game_prefab_world(world_dir, "StreamingTestHarvest", project, k); JAGE_CHECK(held); if (!held) return; }
    const std::string dir = scene_dir(project, "world/" + grid64().key_of(k % 2, k / 2));
    std::uint32_t statics[2] = {};
    for (int loaded = 0; loaded < 2; ++loaded) {
        if (loaded == 1) jage::schema::register_declared<StreamingTestHarvest>("StreamingTestHarvest", 1, true, [](jage::schema::Builder<StreamingTestHarvest>& t) { t.field("value", &StreamingTestHarvest::value); });
        std::vector<std::uint8_t> client_bytes, server_bytes;
        st::ClientStats cs;
        st::PackageStats ss;
        std::vector<sc::Issue> issues;
        std::string error;
        JAGE_CHECK(bake(project, k % 2, k / 2, client_bytes, cs) && st::bake_server_chunk(project, dir, grid64(), k % 2, k / 2, server_bytes, ss, issues));
        st::ClientPackage client;
        st::ServerPackage ground, server;
        JAGE_CHECK(st::decode_client_package(client_bytes, client, error) && st::decode_server_package(client.statics, ground, error) && st::decode_server_package(server_bytes, server, error));
        JAGE_CHECK(ground.statics.size() == server.statics.size() && std::memcmp(ground.statics.data(), server.statics.data(), server.statics.size_bytes()) == 0);
        JAGE_CHECK((cs.unregistered != 0) == (loaded == 0) && (ss.unregistered != 0) == (loaded == 0) && ground.header.schema == 0);
        statics[loaded] = cs.statics;
    }
    std::printf("    static colliders without the game's code %u, with it %u\n", statics[0], statics[1]);
    JAGE_CHECK(statics[0] == 11 && statics[1] == 10);
}

// The editor packs without the game's code and jage play with it: play bakes again only the chunk whose component the editor did not know,
// and the editor then keeps what play made.
struct StreamingTestQuarry { float value = 0; };
JAGE_TEST(client, a_chunk_baked_without_the_games_code_is_baked_once_more_with_it) {
    const Pool pool(0);
    sc::Project project;
    std::uint32_t k = 0;
    const jage::test::TempDir world_dir("streaming-client-game-code", false);
    { const bool held = game_prefab_world(world_dir, "StreamingTestQuarry", project, k); JAGE_CHECK(held); if (!held) return; }
    st::PackResult editor, editor_again, play, play_again;
    std::string error;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, editor, error) && st::pack_world(project, "world", st::PackageTarget::Client, 2, editor_again, error));
    jage::schema::register_declared<StreamingTestQuarry>("StreamingTestQuarry", 1, true, [](jage::schema::Builder<StreamingTestQuarry>& t) { t.field("value", &StreamingTestQuarry::value); });
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, play, error) && st::pack_world(project, "world", st::PackageTarget::Client, 2, play_again, error));
    JAGE_CHECK(editor.baked == 4 && editor_again.baked == 0 && play.baked == 1 && play.reused == 3 && play_again.baked == 0);
}

namespace {
std::atomic<int> g_unknown_lines{0};
void count_unknown_lines(const jage::core::Diagnostic& d, void*) {
    if (d.subsystem == "streaming" && d.message.find("unknown component") != std::string_view::npos) ++g_unknown_lines;
}
}  // namespace

// Bug: the index's state kept "unknown component" of a chunk the editor read without the game's code, and jage play, which had loaded it,
// ended with that error until the cache was deleted.
struct StreamingTestAnvil { float value = 0; };
JAGE_TEST(client, an_unknown_component_is_no_error_any_more_once_the_games_code_is_loaded) {
    const Pool pool(0);
    sc::Project project;
    std::uint32_t k = 0;
    const jage::test::TempDir world_dir("streaming-client-game-own", false);
    { const bool held = client_world(world_dir, 5, project, &k); JAGE_CHECK(held); if (!held) return; }
    const std::string dir = scene_dir(project, "world/" + grid64().key_of(k % 2, k / 2));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(dir, issues));
    doc.find(doc.roots().front())->components["StreamingTestAnvil"] = j::Value(j::Object{{"value", j::Value(1.0)}});
    JAGE_CHECK(doc.save(dir, issues, false));
    st::PackResult editor, play;
    std::string error;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, editor, error) && editor.left_out.size() == 1 && editor.left_out.front().part == "StreamingTestAnvil");
    jage::schema::register_declared<StreamingTestAnvil>("StreamingTestAnvil", 1, true, [](jage::schema::Builder<StreamingTestAnvil>& t) { t.field("value", &StreamingTestAnvil::value); });
    const bool packed = st::pack_world(project, "world", st::PackageTarget::Client, 2, play, error);
    if (!packed) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(packed && play.left_out.empty() && play.baked == 1);
}

// Bug: a world opened without the game's code wrote one error per object of a game component
JAGE_TEST(client, components_no_loaded_code_knows_are_one_entry_per_type_with_their_count) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-no-code", false);
    { const bool held = client_world(world_dir, 5, project); JAGE_CHECK(held); if (!held) return; }
    for (const std::uint32_t k : {0u, 1u}) {
        const std::string dir = scene_dir(project, "world/" + grid64().key_of(k, 0));
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(dir, issues));
        const j::Value placed = doc.find(doc.roots().front())->components.at("Transform");
        for (int i = 0; i < 100; ++i) {
            sc::Entity& e = doc.create("Rock " + std::to_string(i), {});
            e.components["Transform"] = placed;
            e.components["Nobodys.Ore"] = j::Value(j::Object{{"grade", j::Value(1.0)}});
            if (k == 1 && i < 40) e.components["Nobodys.Vein"] = j::Value(j::Object{});
            if (k == 1 && i < 10) e.components["Nobodys.Seam"] = j::Value(j::Object{});
        }
        JAGE_CHECK(doc.save(dir, issues, false));
    }
    std::string error;
    std::map<std::string, std::string> named;  // the object each type names is the same in every pack
    for (const st::PackageTarget target : {st::PackageTarget::Client, st::PackageTarget::Server}) {
        st::PackResult r;
        const bool packed = st::pack_world(project, "world", target, 2, r, error);
        if (!packed) std::printf("    %s\n", error.c_str());
        for (const st::LeftOut& l : r.left_out) std::printf("    %s\n", l.text().c_str());
        JAGE_CHECK(packed && r.left_out.size() == 3);
        if (r.left_out.size() != 3) continue;
        for (const st::LeftOut& l : r.left_out) JAGE_CHECK(named.emplace(l.part, l.object()).first->second == l.object());
        // types whose names share what stands before a dot are a line each
        void* user = nullptr;
        const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
        g_unknown_lines = 0;
        jage::core::set_diagnostic_sink(&count_unknown_lines, nullptr);
        st::report_left_out(r.left_out);
        jage::core::set_diagnostic_sink(before, user);
        jage::test::install_sink();
        JAGE_CHECK(g_unknown_lines.load() == 3);
        for (const st::LeftOut& l : r.left_out) JAGE_CHECK(l.objects == (l.part == "Nobodys.Ore" ? 200u : l.part == "Nobodys.Vein" ? 40u : 10u) && l.stable != 0 && l.text().find(std::to_string(l.objects - 1) + " more objects") != std::string::npos);
    }
}

// A pack that ends early leaves no record of a package it overwrote: the records go before the packages are written.
JAGE_TEST(client, a_pack_that_ends_early_leaves_no_record_of_what_it_overwrote) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-early-end", false);
    { const bool held = client_world(world_dir, 5, project); JAGE_CHECK(held); if (!held) return; }
    st::PackResult packed;
    std::string error, keys;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error) && st::streaming_cache_path(project, "world", "client.keys", keys, error));
    const auto recorded = [&](std::size_t unit) {
        // per unit the key, the SHA-256, the bytes, the time and the schema
        std::vector<std::uint8_t> raw;
        std::uint64_t bytes = 0;
        JAGE_CHECK(p::read_file(keys, raw) && raw.size() == 4 * 88 + 8);
        if (raw.size() == 4 * 88 + 8) std::memcpy(&bytes, raw.data() + unit * 88 + 64, 8);
        return bytes != 0;
    };
    JAGE_CHECK(recorded(0) && recorded(1) && recorded(2) && recorded(3));
    // the chunks 0 and 1 change; a folder stands where the package of chunk 1 goes, so the pack ends after it wrote chunk 0's
    for (const std::uint32_t k : {0u, 1u}) {
        const std::string dir = scene_dir(project, "world/" + grid64().key_of(k, 0));
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(dir, issues));
        doc.find(doc.roots().front())->name = "Changed";
        JAGE_CHECK(doc.save(dir, issues, false));
    }
    const std::string blocked = st::packed_package_path(project, "world", st::PackageTarget::Client, "001_000");
    JAGE_CHECK(p::remove_file(blocked) && p::create_directories(p::join(blocked, "x")));
    JAGE_CHECK(!st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error));
    JAGE_CHECK(!recorded(0) && !recorded(1) && recorded(2) && recorded(3));
    JAGE_CHECK(p::remove_directory(blocked) && st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error) && packed.baked == 2 && packed.reused == 2);
}

namespace {
// The streaming Warnings said while it lives.
class PackSaid {
public:
    PackSaid() { previous_ = jage::core::diagnostic_sink(&user_); jage::core::set_diagnostic_sink(&PackSaid::take, const_cast<PackSaid*>(this)); }
    ~PackSaid() { jage::core::set_diagnostic_sink(previous_, user_); jage::test::install_sink(); }
    PackSaid(const PackSaid&) = delete;
    PackSaid& operator=(const PackSaid&) = delete;
    [[nodiscard]] int count() const { const std::lock_guard lock(mutex_); return count_; }
    [[nodiscard]] std::string text() const { const std::lock_guard lock(mutex_); return text_; }
private:
    static void take(const jage::core::Diagnostic& d, void* user) {
        if (d.subsystem != "streaming" || d.severity != jage::core::Severity::Warning) return;
        auto& me = *static_cast<PackSaid*>(user);
        const std::lock_guard lock(me.mutex_);
        ++me.count_;
        me.text_ = std::string(d.message);
    }
    mutable std::mutex mutex_;
    int count_ = 0;
    std::string text_;
    void* user_ = nullptr;
    jage::core::DiagnosticSink previous_ = nullptr;
};
}  // namespace

JAGE_TEST(client, missing_renderer_sources_warn_once_per_type_in_the_chunk) {
    st::link_streaming_components();
    sc::Document doc;
    for (const char* type : {"Water", "WaterFall", "SplineSweep", "SplineArray", "GroundPatch"}) {
        for (int i = 0; i < 2; ++i) doc.create(type, {}).components[type] = j::Value(j::Object{});
    }
    doc.create("marker", {}).components["Transform"] = j::Value(j::Object{});
    std::vector<std::uint8_t> bytes;
    st::ClientStats stats;
    std::vector<sc::Issue> issues;
    const PackSaid said;
    JAGE_CHECK(st::bake_client_package(doc, "shoal", st::ChunkSlot::cell(grid64(), 0, 0), bytes, stats, issues));
    JAGE_CHECK(stats.dropped == 11 && said.count() == 5 && said.text().find("shoal") != std::string::npos);
}

// An animator finds what it moves by name: the chunk keeps every object below it with its name, but no ragdoll, and nothing of the sort without one.
JAGE_TEST(client, an_animator_comes_with_the_objects_below_it_and_their_names) {
    JAGE_CHECK(jage::schema::find_type("Animator") != nullptr);
    sc::Document doc;
    const auto add = [&doc](const char* name, sc::LocalId parent, const char* type) {
        sc::Entity& e = doc.create(name, parent);
        e.components["Transform"] = j::Value(j::Object{});
        if (type != nullptr) e.components[type] = j::Value(j::Object{});
        return e.id;
    };
    const sc::LocalId hero = add("Hero", {}, "Animator"), hip = add("Hip", hero, nullptr), knee = add("Knee", hip, nullptr), body = add("Body", hip, "RagdollBone"), tip = add("Tip", body, nullptr);
    const sc::LocalId rock = add("Rock", {}, "StreamingTestClientOnly"), moss = add("Moss", rock, "StreamingTestClientOnly"), marker = add("Marker", rock, nullptr);
    const st::ChunkSlot slot = st::ChunkSlot::cell(grid64(), 0, 0);
    std::vector<std::uint8_t> bytes;
    st::ClientStats stats;
    std::vector<sc::Issue> issues;
    st::ClientPackage pkg;
    std::string error;
    const PackSaid said;
    { const bool held = st::bake_client_package(doc, "herd", slot, bytes, stats, issues) && st::decode_client_package(bytes, pkg, error); JAGE_CHECK(held); if (!held) return; }
    e::World world;
    std::vector<e::Entity> rows;
    JAGE_CHECK(st::commit_client_package(world, pkg, rows, error) && said.count() == 0 && stats.dropped == 3);
    const auto stable_of = [&doc](sc::LocalId id) { const sc::Entity* at = doc.find(id); return at != nullptr ? at->stable : std::uint64_t{0}; };
    const auto name = [&](sc::LocalId id) {
        const e::Entity row = e::find_stable(world, stable_of(id));
        const sc::EntityName* n = row.valid() ? world.get_read<sc::EntityName>(row) : nullptr;
        return n != nullptr ? std::string(jage::schema::intern_text(n->name)) : std::string(row.valid() ? "-" : "gone");
    };
    std::string kept;
    for (const sc::LocalId id : {hero, hip, knee, body, tip, rock, moss, marker}) kept += name(id) + " ";
    std::printf("    %s\n", kept.c_str());
    JAGE_CHECK(kept == "- Hip Knee gone gone - - gone ");
    // an edit of a name an animator reads needs a new bake, any other name is the document's alone
    const auto renamed = [&](sc::LocalId id) { doc.find(id)->name = "Other"; return st::update_client_row(world, slot.chunk, *doc.find(id), stable_of, {}); };
    JAGE_CHECK(renamed(knee) == st::RowUpdate::Rebake && renamed(moss) != st::RowUpdate::Rebake && renamed(hero) != st::RowUpdate::Rebake);
}

// Two packs of a world never mix: the second waits and names the process it waits for, and takes the lock of one that was killed.
JAGE_TEST(client, a_pack_waits_for_the_process_that_packs_and_goes_on_when_that_one_is_killed) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-pack-lock", false);
    JAGE_CHECK(client_world(world_dir, 4, project));
    st::PackResult packed;
    std::string error, lock_path, out;
    JAGE_CHECK(st::streaming_cache_path(project, "world", "pack.lock", lock_path, error) && p::create_directories(std::string(p::parent_path(lock_path))));
    p::Process holder;
    const std::string_view args[] = {"hold-pack-lock", lock_path};
    { const bool held = holder.start(p::ProgramClass::Engine, p::executable_path(), args) && holder.read_until(out, "holding", 60000); JAGE_CHECK(held); if (!held) return; }
    // an editor does not wait, a command waits its time: both name the process
    JAGE_CHECK(st::pack_running(project, "world") && !st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error, 0) && packed.busy);
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(error.find("process " + std::to_string(holder.pid()) + " packs world world") != std::string::npos);
    JAGE_CHECK(!st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error, 0.2) && packed.busy && error.find("waited") != std::string::npos);
    const std::atomic<bool> stopped{true};
    JAGE_CHECK(!st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error, 5, &stopped) && error == "stopped");
    const PackSaid said;
    {
        jage::test::Thread killer([&] {
            for (const jage::test::HangDeadline wait(60); said.count() == 0 && wait.open();) p::sleep_ns(5'000'000);
            holder.kill();
        });
        JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error));
        killer.join();
    }
    std::printf("    %s\n", said.text().c_str());
    JAGE_CHECK(packed.baked == 4 && said.count() == 1 && said.text().find("process " + std::to_string(holder.pid())) != std::string::npos);
    (void)holder.wait(60000);
}

// Bug: a package another process overwrote, or a pack that ended before its keys, kept its old record: the index named other bytes than the
// file's and jage play ended with "changed since its pack" until the cache was deleted.
JAGE_TEST(client, a_package_overwritten_since_its_record_is_baked_again_and_the_others_are_not) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-overwritten", false);
    JAGE_CHECK(client_world(world_dir, 4, project));
    st::PackResult first, again;
    std::string error;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, first, error); JAGE_CHECK(held); if (!held) return; }
    const std::string overwritten = st::packed_package_path(project, "world", st::PackageTarget::Client, "001_000"), copied = st::packed_package_path(project, "world", st::PackageTarget::Client, "000_001");
    std::vector<std::uint8_t> bytes, kept;
    JAGE_CHECK(p::read_file(overwritten, bytes) && p::read_file(copied, kept));
    const std::vector<std::uint8_t> good = bytes;
    bytes.back() ^= 1;
    // the state itself: the record keeps the key and the size, the file holds other bytes
    JAGE_CHECK(p::write_file(overwritten, bytes) && p::write_file(copied, kept));
    p::FileInfo info;  // a volume's clock may stand still between two writes
    JAGE_CHECK(p::stat(overwritten, info) && p::set_modified_time(overwritten, info.modified_ns + 2'000'000'000));
    {
        const PackSaid said;
        JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, again, error));
        std::printf("    %s\n", said.text().c_str());
        JAGE_CHECK(said.count() == 1 && said.text().find("001_000 (another time and another hash)") != std::string::npos && said.text().find("000_001") == std::string::npos);
    }
    JAGE_CHECK(again.baked == 1 && again.reused == 3 && p::read_file(overwritten, bytes) && bytes == good);
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::read(again.index, index, error));
    const st::PackageEntry* pe = index.package(st::PackageTarget::Client, index.find("001_000"));
    JAGE_CHECK(pe != nullptr && std::memcmp(pe->sha256, jage::core::sha256(bytes).bytes.data(), 32) == 0);
}

// Bug: the client package carried no colliders, so a predicted body had no ground in a streamed chunk and fell through it.
JAGE_TEST(client, a_predicted_body_walks_over_three_chunk_borders_on_streamed_ground) {
    const Pool pool(0);
    jage::physics::link_physics_components();
    st::link_streaming_components();
    const jage::test::TempDir folder_tmp_3("streaming-client-ground", false);
    const std::string& folder = folder_tmp_3.path();
    sc::WorldSpec spec;
    spec.count_x = 4;
    spec.count_z = 1;
    spec.cell = 128;
    spec.entities = sc::Distribution{3, 4, 4, 4, 12};
    spec.colliders = sc::Distribution{1, 2, 2, 2, 5};
    spec.terrain = 17;
    spec.paint = 4;
    sc::WorldReport report;
    sc::Project project;
    std::string error;
    { const bool held = sc::generate_synthetic_world(folder, spec, report, error) && project.open(folder, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    // a second layer on every quad: the view of it stays whole when the statics leave the held bytes
    std::vector<std::uint16_t> soft(256);
    for (std::size_t i = 0; i < soft.size(); ++i) soft[i] = static_cast<std::uint16_t>(i % 4 | ((1 + i % 255) << 8));
    sc::WorldGrid row;
    row.cell = 128; row.count_x = 4; row.count_z = 1;
    for (std::uint32_t x = 0; x < 4; ++x) {
        std::string chunk;
        JAGE_CHECK(project.scene_path("world/" + row.key_of(x, 0), "", chunk, error) && p::write_file(p::join(chunk, sc::kBlendFile), sc::blend_bytes(16, soft)));
    }
    st::PackResult packed;
    st::WorldIndex index;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error) && st::WorldIndex::read(packed.index, index, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    PathReader files;
    for (std::uint32_t u = 0; u < index.unit_count(); ++u) files.paths.push_back(st::packed_package_path(project, "world", st::PackageTarget::Client, index.unit_name(u)));
    e::World world;
    st::Residency residency;
    st::ResidencyProfile profile = st::ResidencyProfile::client();
    profile.late = st::LatePolicy::Wait;  // the tick is the clock here
    profile.lead_ticks = 10;
    FakeAssets assets;
    assets.bound = true;
    residency.set_chunk_assets(assets.table());
    { const bool held = residency.attach(world, index, files.reader(), profile, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    const e::Entity body = world.create<sc::Transform, jage::physics::CharacterMotor, st::StreamingSource>();
    world.get<st::StreamingSource>(body)->linger_s = 0;
    world.get<sc::Transform>(body)->position = {64, 70, 64};
    sc::TransformSystem transforms;
    (void)transforms.update(world);
    // the start: held as a loading screen holds until the body's chunk and the one ahead are in
    std::uint64_t tick = 0;
    for (; tick < 3000 && !(residency.activated(0) && residency.activated(1)); ++tick) {
        residency.update(world, tick);
        residency.commit(world, tick);
        p::sleep_ns(1'000'000);
    }
    { const bool held = residency.activated(0) && residency.activated(1); JAGE_CHECK(held); if (!held) return; }
    // set down on the streamed ground of its chunk
    {
        jage::physics::Hit start;
        const bool held = jage::physics::raycast(world, {64, 200, 64}, {0, -1, 0}, 400, start);
        JAGE_CHECK(held);
        if (!held) return;
        world.get<sc::Transform>(body)->position.y = start.point.y + 0.05f;
    }
    constexpr float dt = 1.0f / 60.0f;
    jage::physics::MotorInput run;
    run.y = 1;
    run.yaw = 90;
    run.gait = jage::physics::Gait::Run;
    std::uint32_t at = index.locate(64, 0, 64), borders = 0, misses = 0, below = 0, voids = 0, air = 0, longest_air = 0, steps = 0;
    for (; steps < 7000 && world.get_read<sc::Transform>(body)->position.x < 3 * 128 + 32; ++steps, ++tick) {
        residency.update(world, tick);
        residency.commit(world, tick);
        (void)jage::physics::motor_step(world, body, steps < 60 ? jage::physics::MotorInput{} : run, dt);
        (void)transforms.update(world);
        const auto pos = world.get_read<sc::Transform>(body)->position;
        const std::uint32_t c = index.locate(static_cast<double>(pos.x), static_cast<double>(pos.y), static_cast<double>(pos.z));
        if (c != at) { ++borders; at = c; if (!residency.activated(c)) ++misses; }
        jage::physics::Hit hit;
        if (!jage::physics::raycast(world, {pos.x, 200, pos.z}, {0, -1, 0}, 400, hit)) { ++voids; continue; }
        if (pos.y < hit.point.y - 0.3f) ++below;
        air = world.get_read<jage::physics::CharacterMotor>(body)->grounded ? 0u : air + 1;
        longest_air = std::max(longest_air, air);
    }
    std::printf("    %u steps, %u borders, %u entered before their activation, %u over no ground, %u below it, %u steps in the air at most\n", steps, borders, misses, voids, below, longest_air);
    JAGE_CHECK(borders == 3 && misses == 0);
    JAGE_CHECK(voids == 0 && below == 0);
    // over a crest it may leave the ground for a moment and land again; a fall through it would never land
    JAGE_CHECK(longest_air < 60 && world.get_read<jage::physics::CharacterMotor>(body)->grounded);
    // every chunk's terrain went to the asset side before its assets were wanted, and each view read whole until its release
    std::printf("    %u terrain views, %u before their want of %u, %u released, %u held whole to their release\n", assets.terrains, assets.terrain_before_want, assets.wanted, assets.released, assets.views_held);
    JAGE_CHECK(assets.terrains == assets.wanted && assets.terrain_before_want == assets.wanted && assets.wanted >= 4);
    std::uint32_t loaded_views = 0, whole = 0;
    for (std::uint32_t c = 0; c < assets.views.size(); ++c) {
        const st::ClientTerrain& v = assets.views[c];
        if (v.head == nullptr) continue;
        ++loaded_views;
        std::vector<std::uint8_t> bytes;
        st::ClientPackage baked;
        JAGE_CHECK(p::read_file(files.paths[c], bytes) && st::decode_client_package(bytes, baked, error) && baked.terrain.blend.size() == 18u * 18u && std::equal(v.blend.begin(), v.blend.end(), baked.terrain.blend.begin(), baked.terrain.blend.end()));
        whole += residency.state(c) != st::ChunkState::Unloaded && v.head->samples == 17 && v.codes.size() == 21u * 21u && v.quads.size() == 18u * 18u ? 1u : 0u;
    }
    JAGE_CHECK(assets.views_held == assets.released && loaded_views >= 1 && whole == loaded_views);
}

// Every row a stream made stands on bytes that live as long as it does: its own, or the package's its chunk keeps.
bool rows_are_kept(e::World& world) {
    bool kept = true;
    e::Query rows(world, e::QueryDesc{.all = {e::type_id<sc::SceneOwner>()}, .include_disabled = true});
    for (const e::ChunkView& v : rows.chunks()) kept = kept && v.archetype->chunk_storage(v.chunk_index) != nullptr;
    return kept;
}

JAGE_TEST(client, a_residency_changes_its_world_and_comes_back_with_no_row_block_or_read_left_over) {
    const Pool pool(0);
    jage::physics::link_physics_components();
    st::link_streaming_components();
    const jage::test::TempDir folder_tmp("streaming-client-worlds", false);
    sc::WorldSpec spec;
    spec.count_x = 4;
    spec.count_z = 1;
    spec.cell = 128;
    spec.entities = sc::Distribution{3, 4, 4, 4, 12};
    spec.colliders = sc::Distribution{1, 2, 2, 2, 5};
    spec.terrain = 17;
    sc::WorldReport report;
    sc::Project project;
    std::string error;
    st::PackResult packed;
    st::WorldIndex index;
    { const bool held = sc::generate_synthetic_world(folder_tmp.path(), spec, report, error) && project.open(folder_tmp.path(), error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    sc::WorldGrid grid;
    grid.cell = spec.cell;
    grid.count_x = spec.count_x;
    grid.count_z = spec.count_z;
    for (std::uint32_t x = 0; x < spec.count_x; ++x) {  // a row a client draws in every chunk
        sc::Document doc;
        std::vector<sc::Issue> issues;
        const std::string dir = scene_dir(project, "world/" + grid.key_of(x, 0));
        JAGE_CHECK(doc.load(dir, issues));
        doc.create("lamp", {}).components["StreamingTestClientOnly"] = j::Value(j::Object{{"glow", j::Value(2.0)}});
        JAGE_CHECK(doc.save(dir, issues));
    }
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error) && st::WorldIndex::read(packed.index, index, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    PathReader files;
    for (std::uint32_t u = 0; u < index.unit_count(); ++u) files.paths.push_back(st::packed_package_path(project, "world", st::PackageTarget::Client, index.unit_name(u)));
    const auto made = [] {
        auto w = std::make_unique<e::World>();
        const e::Entity body = w->create<sc::Transform, st::StreamingSource>();
        w->get<st::StreamingSource>(body)->linger_s = 0;
        w->get<sc::Transform>(body)->position = {64, 70, 64};
        sc::TransformSystem transforms;
        (void)transforms.update(*w);
        return w;
    };
    const auto hits = [](e::World& w) { jage::physics::Hit h; return jage::physics::raycast(w, {64, 200, 64}, {0, -1, 0}, 400, h); };
    const auto blocks = [&](e::World& w) { std::uint32_t n = 0; for (std::uint32_t c = 0; c < index.unit_count(); ++c) n += jage::physics::static_block_resident(w, c) ? 1u : 0u; return n; };
    std::unique_ptr<e::World> host = made(), joined = made();
    const std::size_t bare = host->entity_count();
    st::Residency residency;
    st::ResidencyProfile profile = st::ResidencyProfile::client();
    profile.lead_ticks = 10;
    FakeAssets assets;
    assets.bound = true;
    residency.set_chunk_assets(assets.table());
    { const bool held = residency.attach(*host, index, files.reader(), profile, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    std::uint64_t tick = 0;
    const auto settle = [&](e::World& w) {
        for (int i = 0; i < 5000; ++i) {
            residency.update(w, ++tick);
            residency.commit(w, tick);
            if (residency.activated(0) && residency.settled() && residency.pending_activations() == 0 && residency.pending_loads() == 0) return true;
            p::sleep_ns(1'000'000);
        }
        return false;
    };
    { const bool held = settle(*host); JAGE_CHECK(held); if (!held) return; }
    const std::size_t rows = host->entity_count();
    const std::uint32_t resident = blocks(*host);
    const st::ResidencyCounters first = residency.counters();
    JAGE_CHECK(rows > bare && resident == first.activated && resident >= 2 && hits(*host));
    JAGE_CHECK(!residency.enter(*joined, tick, error) && residency.world() == host.get());
    const st::StaticPromotion promoted[1] = {{0, 12345}};
    JAGE_CHECK(residency.follow_promotions(promoted, false, error) && residency.promoted(0, 12345) && st::residency_of(*host) == &residency);
    // a slice of no time still takes one step, so the change ends, and it is spread
    std::uint32_t slices = 1;
    while (!residency.leave(++tick, 0) && slices < 1000) { ++slices; residency.update(*host, tick); }
    JAGE_CHECK(slices > 1 && slices < 1000 && residency.world() == nullptr);
    JAGE_CHECK(host->entity_count() == bare && blocks(*host) == 0 && !hits(*host) && residency.counters().activated == 0);
    JAGE_CHECK(residency.promotions().empty() && !residency.promoted(0, 12345) && st::residency_of(*host) == nullptr);
    JAGE_CHECK(residency.enter(*joined, ++tick, error) && settle(*joined));
    JAGE_CHECK(st::residency_of(*joined) == &residency);
    JAGE_CHECK(joined->entity_count() == rows && blocks(*joined) == resident && hits(*joined) && !hits(*host));
    JAGE_CHECK(residency.counters().reads == first.reads && residency.counters().loaded == first.loaded);
    // the joined world is destroyed, the host's streams again, and so on: the same rows, blocks, reads and bytes every time
    std::uint32_t uneven = 0;
    for (int round = 0; round < 10; ++round) {
        residency.drop_world(++tick);
        joined.reset();
        const bool back = residency.enter(*host, ++tick, error) && settle(*host);
        uneven += !back || host->entity_count() != rows || blocks(*host) != resident || !hits(*host) ? 1u : 0u;
        joined = made();
        const bool away = residency.leave(++tick, INT64_MAX) && residency.enter(*joined, ++tick, error) && settle(*joined);
        uneven += !away || host->entity_count() != bare || blocks(*host) != 0 || joined->entity_count() != rows || blocks(*joined) != resident || !hits(*joined) ? 1u : 0u;
    }
    const st::ResidencyCounters last = residency.counters();
    std::printf("    %u slices to leave, %u uneven of 20 changes, %llu reads, %zu bytes before and %zu after\n", slices, uneven, static_cast<unsigned long long>(last.reads), static_cast<std::size_t>(first.resident_bytes), static_cast<std::size_t>(last.resident_bytes));
    JAGE_CHECK(uneven == 0 && last.reads == first.reads && last.loaded == first.loaded && last.activated == first.activated && last.resident_bytes == first.resident_bytes);
    // Bug: a new residency was refused by a world an ended one had streamed. It takes over what that one left, and the ground is there at every tick.
    residency.close();
    JAGE_CHECK(joined->entity_count() == rows && blocks(*joined) == resident && hits(*joined) && rows_are_kept(*joined));
    for (int round = 0; round < 3; ++round) {
        st::Residency next;
        next.set_chunk_assets(assets.table());
        const bool refused = round == 2;
        if (refused) st::Residency::fault_reads(st::Residency::ReadFault::Failed);
        JAGE_CHECK(next.attach(*joined, index, files.reader(), profile, error));
        std::uint32_t without = 0;
        const jage::test::HangDeadline wait;
        const auto done = [&] { return refused ? next.failed(0) && next.state(0) == st::ChunkState::Failed : next.activated(0) && next.settled() && next.pending_activations() == 0 && next.pending_loads() == 0; };
        while (!done() && wait.open()) {
            next.update(*joined, ++tick);
            next.commit(*joined, tick);
            without += hits(*joined) ? 0u : 1u;
            p::sleep_ns(1'000'000);
        }
        st::Residency::fault_reads(st::Residency::ReadFault::None);
        JAGE_CHECK(done() && without == 0 && (refused || (joined->entity_count() == rows && blocks(*joined) == resident)));
        std::printf("    taken over, round %d: %zu rows of %zu, %u blocks of %u, %u ticks without ground\n", round, joined->entity_count(), rows, blocks(*joined), resident, without);
        next.close();
        JAGE_CHECK(rows_are_kept(*joined));
    }
    // the source went to the other end while another world was shown: what stands where it was goes, what stands in the margin is taken over
    e::Query sources(*joined, e::QueryDesc{.all = {e::type_id<st::StreamingSource>()}});
    for (e::ChunkView& v : sources.chunks()) for (sc::Transform& t : v.get<sc::Transform>()) t.position = {448, 70, 64};
    sc::TransformSystem transforms;
    (void)transforms.update(*joined);
    st::Residency far;
    far.set_chunk_assets(assets.table());
    JAGE_CHECK(far.attach(*joined, index, files.reader(), profile, error));
    const jage::test::HangDeadline wait;
    const auto there = [&] { return far.activated(3) && far.activated(1) && far.settled() && far.pending_activations() == 0 && far.pending_loads() == 0 && !hits(*joined); };
    while (!there() && wait.open()) {
        far.update(*joined, ++tick);
        far.commit(*joined, tick);
        p::sleep_ns(1'000'000);
    }
    std::size_t behind = 0;
    e::Query owned(*joined, e::QueryDesc{.all = {e::type_id<sc::SceneOwner>()}, .include_disabled = true});
    for (e::ChunkView& v : owned.chunks()) for (const sc::SceneOwner& o : v.get_read<sc::SceneOwner>()) behind += o.scene == sc::chunk_owner(0) ? 1u : 0u;
    JAGE_CHECK(there() && behind == 0 && !jage::physics::static_block_resident(*joined, 0) && jage::physics::static_block_resident(*joined, 1));
}

// The colliders of a client's chunk stand in the world while its assets still bind, and go with the request.
JAGE_TEST(client, a_chunks_ground_stands_before_its_assets_are_bound_and_goes_with_the_request) {
    const Pool pool(0);
    jage::physics::link_physics_components();
    st::link_streaming_components();
    const jage::test::TempDir folder_tmp("streaming-client-ground", false);
    sc::WorldSpec spec;
    spec.count_x = 4;
    spec.count_z = 1;
    spec.cell = 128;
    spec.entities = sc::Distribution{3, 4, 4, 4, 12};
    spec.colliders = sc::Distribution{1, 2, 2, 2, 5};
    spec.terrain = 17;
    sc::WorldReport report;
    sc::Project project;
    std::string error;
    st::PackResult packed;
    st::WorldIndex index;
    { const bool held = sc::generate_synthetic_world(folder_tmp.path(), spec, report, error) && project.open(folder_tmp.path(), error) && st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error) && st::WorldIndex::read(packed.index, index, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    PathReader files;
    for (std::uint32_t u = 0; u < index.unit_count(); ++u) files.paths.push_back(st::packed_package_path(project, "world", st::PackageTarget::Client, index.unit_name(u)));
    const auto place = [](e::World& w, float x) {
        e::Query sources(w, e::QueryDesc{.all = {e::type_id<st::StreamingSource>()}});
        for (e::ChunkView& v : sources.chunks()) for (sc::Transform& t : v.get<sc::Transform>()) t.position = {x, 70, 64};
        sc::TransformSystem transforms;
        (void)transforms.update(w);
    };
    const auto made = [&place] {
        auto w = std::make_unique<e::World>();
        w->get<st::StreamingSource>(w->create<sc::Transform, st::StreamingSource>())->linger_s = 0;
        place(*w, 64);
        return w;
    };
    const auto hits = [](e::World& w) { jage::physics::Hit h; return jage::physics::raycast(w, {64, 200, 64}, {0, -1, 0}, 400, h); };
    std::unique_ptr<e::World> first = made(), second = made();
    e::World* world = first.get();
    const std::size_t bare = world->entity_count();
    st::ResidencyProfile profile = st::ResidencyProfile::client();
    profile.lead_ticks = 10;
    FakeAssets assets;
    st::Residency residency;
    residency.set_chunk_assets(assets.table());
    { const bool held = residency.attach(*world, index, files.reader(), profile, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    std::uint64_t tick = 0;
    const auto run = [&](const auto& done) {
        const jage::test::HangDeadline wait;
        while (!done() && wait.open()) {
            residency.update(*world, ++tick);
            while (residency.commit_ground(*world, tick)) {}
            residency.commit(*world, tick);
            p::sleep_ns(1'000'000);
        }
        return done();
    };
    const auto stands = [&](std::uint32_t c) { return jage::physics::static_block_resident(*world, c); };
    // the two chunks of the activate ring, not the read one of the load ring, and nothing of the picture
    const auto ground = [&] { return residency.ground_in(0) && residency.ground_in(1) && stands(0) && stands(1); };
    const auto ahead = [&] { return run(ground) && hits(*world) && !stands(2) && !residency.ground_in(2) && !residency.activated(0) && !residency.activated(1) && world->entity_count() == bare; };
    JAGE_CHECK(ahead() && residency.pending_activations() == 2);
    // the request goes, and comes back: with the layer, with the package, with the world
    for (const st::LayerState off : {st::LayerState::Loaded, st::LayerState::Unloaded}) {
        JAGE_CHECK(residency.set_layer_state(0, off) && run([&] { return residency.pending_activations() == 0; }) && !stands(0) && !stands(1) && !hits(*world) && !residency.ground_in(0));
        JAGE_CHECK(residency.set_layer_state(0, st::LayerState::Activated) && ahead());
    }
    JAGE_CHECK(residency.refresh(*world, 0, ++tick, error) && !stands(0) && !residency.ground_in(0) && ahead());
    while (!residency.leave(++tick, INT64_MAX)) {}
    JAGE_CHECK(!stands(0) && !stands(1) && !hits(*world));
    world = second.get();
    JAGE_CHECK(residency.enter(*world, ++tick, error) && ahead());
    residency.drop_world(++tick);
    second = made();
    world = second.get();
    JAGE_CHECK(residency.enter(*world, ++tick, error) && ahead());
    // a static that became an entity leaves the ground too
    const st::StaticPromotion promoted[1] = {{0, 12345}};
    JAGE_CHECK(residency.follow_promotions(promoted, false, error) && stands(0) && hits(*world));
    // the picture comes to the ground that is there, once
    assets.bound = true;
    JAGE_CHECK(run([&] { return residency.activated(0) && residency.activated(1) && residency.settled(); }));
    JAGE_CHECK(ground());
    JAGE_CHECK(hits(*world));
    JAGE_CHECK(residency.counters().failures == 0);
    place(*world, 448);
    JAGE_CHECK(run([&] { return residency.activated(3) && residency.settled(); }));
    JAGE_CHECK(!stands(0) && !residency.ground_in(0) && stands(2) && stands(3));
    JAGE_CHECK(!hits(*world));
}

// A Mesh or Convex block stands on its saved shape, which leaves the bytes at the first decode; its mesh is bound nowhere in a player.
JAGE_TEST(client, a_destroyed_world_leaves_mesh_and_convex_ground_the_next_world_stands_on) {
    const Pool pool(0);
    namespace ph = jage::physics;
    ph::link_physics_components();
    st::link_streaming_components();
    const jage::test::TempDir folder_tmp("streaming-client-mesh-worlds", false);
    sc::WorldSpec spec;
    spec.count_x = 2;
    spec.count_z = 1;
    spec.cell = 128;
    spec.entities = spec.colliders = sc::Distribution{1, 1, 1, 1, 2};
    sc::WorldReport report;
    sc::Project project;
    std::string error;
    std::vector<sc::Issue> issues;
    sc::WorldGrid grid;
    grid.cell = spec.cell;
    grid.count_x = spec.count_x;
    grid.count_z = spec.count_z;
    { const bool held = sc::generate_synthetic_world(folder_tmp.path(), spec, report, error) && project.open(folder_tmp.path(), error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    constexpr std::uint64_t kSlab = 0x51fa362800000301ull;
    const std::vector<ph::Vec3> points = {{-8, 0, -8}, {8, 0, -8}, {8, 0, 8}, {-8, 0, 8}, {-8, 1, -8}, {8, 1, -8}, {8, 1, 8}, {-8, 1, 8}};
    const std::vector<std::uint32_t> triangles = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 5, 1, 0, 4, 5, 1, 6, 2, 1, 5, 6, 2, 7, 3, 2, 6, 7, 3, 4, 0, 3, 7, 4};
    ph::bind_mesh(kSlab, points, triangles, ph::MeshOwner::Scenes);
    const std::string dir = scene_dir(project, "world/" + grid.key_of(0, 0));
    sc::Document doc;
    JAGE_CHECK(doc.load(dir, issues));
    const char* const shapes[2] = {"Mesh", "Convex"};
    for (int i = 0; i < 2; ++i) {
        sc::Entity& slab = doc.create(shapes[i], {});
        slab.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(32.0 + 64.0 * i), j::Value(300.0), j::Value(64.0)})}});
        slab.components["Collider"] = j::Value(j::Object{{"shape", j::Value(shapes[i])}, {"mesh", j::Value("51fa362800000301")}});
    }
    JAGE_CHECK(doc.save(dir, issues));
    st::PackResult packed;
    st::WorldIndex index;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error) && st::WorldIndex::read(packed.index, index, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    sc::AssetUsers users(ph::scene_mesh_ids());
    JAGE_CHECK(ph::release_unused_meshes(users) >= 1 && !ph::mesh_bound(kSlab));
    PathReader files;
    for (std::uint32_t u = 0; u < index.unit_count(); ++u) files.paths.push_back(st::packed_package_path(project, "world", st::PackageTarget::Client, index.unit_name(u)));
    const auto made = [] {
        auto w = std::make_unique<e::World>();
        w->get<sc::Transform>(w->create<sc::Transform, st::StreamingSource>())->position = {64, 70, 64};
        sc::TransformSystem transforms;
        (void)transforms.update(*w);
        return w;
    };
    const auto slabs = [](e::World& w) {
        int on = 0;
        for (const float x : {32.0f, 96.0f}) { ph::Hit h; on += ph::raycast(w, {x, 400, 64}, {0, -1, 0}, 300, h) && std::fabs(h.point.y - 301) < 0.05f ? 1 : 0; }
        return on;
    };
    std::unique_ptr<e::World> first = made(), next = made();
    st::Residency residency;
    FakeAssets assets;
    assets.bound = true;
    residency.set_chunk_assets(assets.table());
    { const bool held = residency.attach(*first, index, files.reader(), st::ResidencyProfile::client(), error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    std::uint64_t tick = 0;
    const auto settle = [&](e::World& w) {
        for (int i = 0; i < 5000 && !residency.failed(0); ++i) {
            residency.update(w, ++tick);
            residency.commit(w, tick);
            if (residency.activated(0) && residency.settled() && residency.pending_loads() == 0) return true;
            p::sleep_ns(1'000'000);
        }
        return false;
    };
    JAGE_CHECK(settle(*first) && slabs(*first) == 2);
    residency.drop_world(++tick);
    first.reset();
    JAGE_CHECK(residency.enter(*next, tick, error) && settle(*next));
    std::printf("    failed %d, %d of 2 slabs in the next world\n", residency.failed(0) ? 1 : 0, slabs(*next));
    JAGE_CHECK(slabs(*next) == 2 && !ph::mesh_bound(kSlab));
}

namespace {

// a 3 x 3 world of 512 m cells with terrain, 8 paint layers and holes in 2 chunks (manual 41, "The large-world test world")
bool terrain_world(const jage::test::TempDir& root, sc::Project& project, sc::WorldReport& report) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    const std::string& folder = root.path();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 3;
    spec.cell = 512;
    spec.entities = sc::Distribution{4, 4, 4, 4, 33};
    spec.colliders = sc::Distribution{2, 2, 2, 2, 17};
    spec.terrain = jage::test::sanitized() ? 65 : 513;
    spec.paint = 8;
    spec.holes = 2;
    std::string error;
    if (!sc::generate_synthetic_world(folder, spec, report, error) || !project.open(folder, error)) { std::printf("  %s\n", error.c_str()); return false; }
    return true;
}

bool read_aligned(const std::string& path, std::vector<std::uint8_t>& out) { return p::read_file(path, out); }

}  // namespace

// A tile file below a chunk that links out of the project, with the bytes it had: the server and the client bake refuse it at the read.
#if !defined(_WIN32)
JAGE_TEST(client, a_tile_file_linked_out_of_the_project_fails_the_server_and_the_client_bake) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    const jage::test::TempDir world_dir("streaming-tile-link-out", false), away_dir("streaming-tile-link-out-away", false);
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{1, 1, 1, 1, 4};
    spec.colliders = spec.entities;
    spec.terrain = 9;
    sc::WorldReport report;
    sc::Project project;
    std::string error;
    { const bool held = sc::generate_synthetic_world(world_dir.path(), spec, report, error) && project.open(world_dir.path(), error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    sc::Document w;
    std::vector<sc::Issue> issues;
    { const bool held = w.load(scene_dir(project, "world"), issues) && w.terrain().set; JAGE_CHECK(held); if (!held) return; }
    st::ChunkSlot slot = st::ChunkSlot::cell(w.grid(), 1, 0);
    slot.grid = &w.grid();
    slot.terrain = &w.terrain();
    const std::string chunk = scene_dir(project, "world/" + w.grid().key_of(1, 0));
    const auto bakes = [&](bool& server_ok, bool& client_ok, std::string& said) {
        std::vector<std::uint8_t> out;
        st::PackageStats ss;
        st::ClientStats cs;
        std::vector<sc::Issue> found;
        server_ok = st::bake_server_chunk(project, chunk, slot, out, ss, found);
        for (const sc::Issue& i : found) said += i.text() + "\n";
        found.clear();
        client_ok = st::bake_client_chunk(project, chunk, slot, out, cs, found);
        for (const sc::Issue& i : found) said += i.text() + "\n";
    };
    bool server_ok = false, client_ok = false;
    std::string said;
    bakes(server_ok, client_ok, said);
    JAGE_CHECK(server_ok && client_ok);
    if (!server_ok || !client_ok) std::printf("  %s", said.c_str());
    const std::string file = p::join(chunk, std::string(sc::kTerrainFile)), away = p::join(away_dir.path(), "tile.heights");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::create_directories(away_dir.path()) && p::read_file(file, bytes) && p::write_file(away, bytes) && p::remove_file(file));
    JAGE_CHECK(::symlink(away.c_str(), file.c_str()) == 0);
    said.clear();
    bakes(server_ok, client_ok, said);
    JAGE_CHECK(!server_ok && !client_ok && said.find("outside its root") != std::string::npos);
    if (server_ok || client_ok) std::printf("  %s", said.c_str());
}
#endif

JAGE_TEST(client, the_terrain_section_carries_the_aproned_codes_and_surface_and_a_cut_short_one_is_refused) {
    sc::Project project;
    sc::WorldReport report;
    const jage::test::TempDir world_dir("streaming-client-terrain", false);
    { const bool held = terrain_world(world_dir, project, report); JAGE_CHECK(held); if (!held) return; }
    std::string error;
    st::PackResult packed;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    sc::Document w;
    std::vector<sc::Issue> issues;
    { const bool held = w.load(scene_dir(project, "world"), issues) && !report.holes.empty(); JAGE_CHECK(held); if (!held) return; }
    const sc::WorldTerrain& t = w.terrain();
    const std::uint32_t k = report.holes.front(), x = k % 3, z = k / 3, s = t.samples;
    const std::string key = w.grid().key_of(x, z);
    std::vector<std::uint8_t> bytes;
    st::ClientPackage pkg;
    { const bool held = read_aligned(st::packed_package_path(project, "world", st::PackageTarget::Client, key), bytes) && st::decode_client_package(bytes, pkg, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    { const bool held = pkg.terrain.head != nullptr; JAGE_CHECK(held); if (!held) return; }
    const st::ClientTerrainHead& h = *pkg.terrain.head;
    JAGE_CHECK(pkg.header.version == st::kClientPackageVersion && pkg.header.sections == 6 && h.samples == s && h.apron == 2 && h.base == t.base && h.quantum == t.quantum && h.hole_quads == 24 && h.ring_bytes == pkg.terrain.apron_holes.size());
    JAGE_CHECK(pkg.terrain.codes.size() == static_cast<std::size_t>(s + 4) * (s + 4) && pkg.terrain.quads.size() == static_cast<std::size_t>(s + 1) * (s + 1));
    // the codes are the aproned heights the server package bakes, each its world code, back to the same float bit for bit
    std::vector<std::uint8_t> tile;
    sc::HeightsHead hh;
    { const bool held = p::read_file(p::join(scene_dir(project, "world/" + key), "terrain.heights"), tile) && sc::check_heights(tile, hh, error); JAGE_CHECK(held); if (!held) return; }
    JAGE_CHECK(std::memcmp(&h.heights, &hh, sizeof hh) == 0);
    std::vector<float> aproned, decoded;
    jage::core::Sha256 apron;
    { const bool held = jage::terrain::apron_heights(p::join(scene_dir(project, "world"), "chunks"), w.grid(), x, z, std::span<const float>(reinterpret_cast<const float*>(tile.data() + 64), static_cast<std::size_t>(s) * s), s, aproned, apron, error); JAGE_CHECK(held); if (!held) return; }
    std::vector<std::uint8_t> holes;
    jage::physics::StaticTerrain desc;
    st::client_terrain_desc(pkg.terrain, decoded, holes, desc);
    std::size_t equal = 0;
    for (std::size_t i = 0; i < aproned.size() && i < decoded.size(); ++i) equal += std::bit_cast<std::uint32_t>(aproned[i]) == std::bit_cast<std::uint32_t>(decoded[i]) ? 1u : 0u;
    JAGE_CHECK(decoded.size() == aproned.size() && equal == aproned.size());
    // the surface map: the tile's paint inside, the cut quads as kCutQuad
    std::vector<std::uint8_t> paint_file;
    std::span<const std::uint8_t> paint;
    { const bool held = p::read_file(p::join(scene_dir(project, "world/" + key), "terrain.paint"), paint_file) && sc::check_paint(paint_file, s - 1, 8, paint, error); JAGE_CHECK(held); if (!held) return; }
    std::uint32_t cut = 0, painted = 0;
    for (std::uint32_t qz = 0; qz + 1 < s; ++qz)
        for (std::uint32_t qx = 0; qx + 1 < s; ++qx) {
            const std::uint8_t v = pkg.terrain.quads[static_cast<std::size_t>(qz + 1) * (s + 1) + qx + 1];
            if (v == jage::terrain::kCutQuad) { ++cut; continue; }
            painted += v == paint[static_cast<std::size_t>(qz) * (s - 1) + qx] ? 1u : 0u;
        }
    JAGE_CHECK(cut == 24 && painted == (s - 1) * (s - 1) - 24 && holes.size() == ((s - 1) * (s - 1) + 7) / 8);
    // a section cut short by one byte, and a package cut short, are refused
    std::vector<std::uint8_t> bad = bytes;
    std::uint32_t section_bytes = 0;
    std::memcpy(&section_bytes, bad.data() + 64 + 5 * 16 + 12, 4);
    JAGE_CHECK(pkg.terrain_bytes == section_bytes);
    section_bytes -= 1;
    std::memcpy(bad.data() + 64 + 5 * 16 + 12, &section_bytes, 4);
    st::ClientPackage refused;
    JAGE_CHECK(!st::decode_client_package(bad, refused, error) && error.find("terrain section") != std::string::npos);
    std::printf("    cut short: %s\n", error.c_str());
    bad.assign(bytes.begin(), bytes.end() - 1);
    JAGE_CHECK(!st::decode_client_package(bad, refused, error) && error.find("section 6") != std::string::npos);
}

JAGE_TEST(client, a_soft_border_travels_in_section_8_and_every_other_package_keeps_its_bytes) {
    sc::Project project;
    sc::WorldReport report;
    const jage::test::TempDir world_dir("streaming-client-blend", false);
    { const bool held = terrain_world(world_dir, project, report); JAGE_CHECK(held); if (!held) return; }
    std::string error;
    st::PackResult packed;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    sc::Document w;
    std::vector<sc::Issue> issues;
    { const bool held = w.load(scene_dir(project, "world"), issues); JAGE_CHECK(held); if (!held) return; }
    const std::uint32_t q = w.terrain().samples - 1, nx = w.grid().count_x, nz = w.grid().count_z;
    const auto read_all = [&](std::vector<std::vector<std::uint8_t>>& out) {
        out.resize(static_cast<std::size_t>(nx) * nz);
        for (std::uint32_t z = 0; z < nz; ++z)
            for (std::uint32_t x = 0; x < nx; ++x) JAGE_CHECK(read_aligned(st::packed_package_path(project, "world", st::PackageTarget::Client, w.grid().key_of(x, z)), out[static_cast<std::size_t>(z) * nx + x]));
    };
    std::vector<std::vector<std::uint8_t>> before, after, back;
    read_all(before);
    // one quad inside chunk (1, 1) and one on its west border: its package and its west neighbour's carry the section
    std::vector<std::uint16_t> blend(static_cast<std::size_t>(q) * q, 0);
    blend[static_cast<std::size_t>(q / 2) * q + q / 2] = 1 | (200 << 8);
    blend[static_cast<std::size_t>(q / 2) * q] = 1 | (90 << 8);
    const std::string file = p::join(scene_dir(project, "world/" + w.grid().key_of(1, 1)), sc::kBlendFile);
    JAGE_CHECK(p::write_file(file, sc::blend_bytes(q, blend)));
    st::PackResult again;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, again, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    read_all(after);
    for (std::size_t i = 0; i < after.size(); ++i) {
        st::ClientPackage pkg;
        JAGE_CHECK(st::decode_client_package(after[i], pkg, error));
        const bool own = i == std::size_t{nx} + 1, west = i == nx;
        JAGE_CHECK((after[i] != before[i]) == (own || west));
        JAGE_CHECK((pkg.header.version == st::kClientPackageVersionBlend) == (own || west) && pkg.terrain.blend.size() == (own || west ? static_cast<std::size_t>(q + 2) * (q + 2) : 0u));
        // the editor's splice gives the baked bytes both ways
        if (own) {
            const std::vector<std::uint16_t> words(pkg.terrain.blend.begin(), pkg.terrain.blend.end());
            std::vector<std::uint8_t> spliced = before[i];
            JAGE_CHECK(st::set_client_blend(spliced, words, error) && spliced == after[i]);
            JAGE_CHECK(st::set_client_blend(spliced, {}, error) && spliced == before[i]);
        }
        if (own) JAGE_CHECK(pkg.terrain.blend[static_cast<std::size_t>(q / 2 + 1) * (q + 2) + q / 2 + 1] == blend[static_cast<std::size_t>(q / 2) * q + q / 2]);
        if (west) JAGE_CHECK(pkg.terrain.blend[static_cast<std::size_t>(q / 2 + 1) * (q + 2) + q + 1] == (1 | (90 << 8)));
    }
    // a section cut short and a word without a share are refused
    std::vector<std::uint8_t> bad = after[std::size_t{nx} + 1];
    std::uint32_t offset = 0, bytes = 0;
    std::memcpy(&offset, bad.data() + 64 + 7 * 16 + 4, 4);
    std::memcpy(&bytes, bad.data() + 64 + 7 * 16 + 12, 4);
    st::ClientPackage refused;
    const std::uint32_t cut = bytes - 2;
    std::memcpy(bad.data() + 64 + 7 * 16 + 12, &cut, 4);
    JAGE_CHECK(!st::decode_client_package(bad, refused, error) && error.find("soft border section") != std::string::npos);
    std::memcpy(bad.data() + 64 + 7 * 16 + 12, &bytes, 4);
    bad[bad.size() - bytes] = 1;
    bad[bad.size() - bytes + 1] = 0;
    JAGE_CHECK(!st::decode_client_package(bad, refused, error) && error.find("without a share") != std::string::npos);
    // without the file every package is the one before
    JAGE_CHECK(p::remove_file(file));
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, again, error));
    read_all(back);
    JAGE_CHECK(back == before);
}

// Bug: soft borders and water flow each took client version 7 with an eighth section; flow is version 8 with section 9.
JAGE_TEST(client, a_chunk_with_soft_borders_and_a_flow_field_carries_both_and_gives_up_either_alone) {
    struct Restore {
        st::FlowSection was = st::flow_section();
        ~Restore() { st::set_flow_section(was); }
    } restore;
    const st::FlowSection fake{
        [](const p::ResolvedRoot*, const sc::Document&, std::vector<std::uint8_t>& out, std::string&) { out.assign({7, 0, 0, 0, 0, 0, 0, 0}); return true; },
        [](std::span<const std::uint8_t> bytes, sc::SceneBinding& to, std::string&) {
            if (bytes.size() != 8 || bytes[0] != 7) return false;
            to = [](e::World&, std::span<const e::Entity>) {};
            return true;
        }};
    std::string error;
    // the same world twice, with soft borders in chunk (1, 1): once without a flow section, once with one in every chunk
    const auto packed = [&](const char* name, st::FlowSection flows, std::vector<std::uint8_t>& own, std::vector<std::uint8_t>& far, std::uint32_t& quads) {
        sc::Project project;
        sc::WorldReport report;
        const jage::test::TempDir world_dir(name, false);
        if (!terrain_world(world_dir, project, report)) return false;
        sc::Document w;
        std::vector<sc::Issue> issues;
        if (!w.load(scene_dir(project, "world"), issues)) return false;
        quads = w.terrain().samples - 1;
        std::vector<std::uint16_t> blend(static_cast<std::size_t>(quads) * quads, 0);
        blend[static_cast<std::size_t>(quads / 2) * quads + quads / 2] = 1 | (200 << 8);
        if (!p::write_file(p::join(scene_dir(project, "world/" + w.grid().key_of(1, 1)), sc::kBlendFile), sc::blend_bytes(quads, blend))) return false;
        st::set_flow_section(flows);
        st::PackResult result;
        if (!st::pack_world(project, "world", st::PackageTarget::Client, 2, result, error)) { std::printf("  %s\n", error.c_str()); return false; }
        return read_aligned(st::packed_package_path(project, "world", st::PackageTarget::Client, w.grid().key_of(1, 1)), own) &&
               read_aligned(st::packed_package_path(project, "world", st::PackageTarget::Client, w.grid().key_of(w.grid().count_x - 1, w.grid().count_z - 1)), far);
    };
    std::vector<std::uint8_t> blend_own, blend_far, both_own, both_far;
    std::uint32_t q = 0;
    { const bool held = packed("streaming-client-blend-alone", st::FlowSection{}, blend_own, blend_far, q); JAGE_CHECK(held); if (!held) return; }
    { const bool held = packed("streaming-client-blend-flow", fake, both_own, both_far, q); JAGE_CHECK(held); if (!held) return; }
    const std::size_t words = static_cast<std::size_t>(q + 2) * (q + 2);
    st::ClientPackage pkg;
    // without a flow field the package is what the soft borders alone made of it
    JAGE_CHECK(st::decode_client_package(blend_own, pkg, error) && pkg.header.version == st::kClientPackageVersionBlend && pkg.header.sections == 8 && pkg.terrain.blend.size() == words && !pkg.flows);
    JAGE_CHECK(st::decode_client_package(blend_far, pkg, error) && pkg.header.version < st::kClientPackageVersionBlend && pkg.terrain.blend.empty() && !pkg.flows);
    // with both, section 8 holds the borders and section 9 the flow; a chunk with the flow alone leaves section 8 empty
    JAGE_CHECK(st::decode_client_package(both_far, pkg, error) && pkg.header.version == st::kClientFlowPackageVersion && pkg.header.sections == 9 && pkg.terrain.blend.empty() && pkg.flows);
    { const bool held = st::decode_client_package(both_own, pkg, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    JAGE_CHECK(pkg.header.version == st::kClientFlowPackageVersion && pkg.header.sections == 9 && pkg.terrain.blend.size() == words && pkg.flows);
    // the editor's splice takes the borders out and puts them back, the flow stays
    const std::vector<std::uint16_t> kept(pkg.terrain.blend.begin(), pkg.terrain.blend.end());
    std::vector<std::uint8_t> spliced = both_own;
    JAGE_CHECK(st::set_client_blend(spliced, {}, error) && spliced != both_own);
    JAGE_CHECK(st::decode_client_package(spliced, pkg, error) && pkg.header.version == st::kClientFlowPackageVersion && pkg.header.sections == 9 && pkg.terrain.blend.empty() && pkg.flows);
    JAGE_CHECK(st::set_client_blend(spliced, kept, error) && spliced == both_own);
    // a version after the newest is refused by its number
    std::vector<std::uint8_t> newer = both_own;
    const std::uint32_t next = st::kClientFlowPackageVersion + 1;
    std::memcpy(newer.data() + 8, &next, 4);
    JAGE_CHECK(!st::decode_client_package(newer, pkg, error) && error.find("client package version " + std::to_string(next)) != std::string::npos);
    // a flow package without a reader names the reader
    st::set_flow_section(st::FlowSection{});
    JAGE_CHECK(!st::decode_client_package(both_own, pkg, error) && error.find("water flow") != std::string::npos);
}

// The index's state holds a digest of each tile's soft borders: a state of the version before it is not read, its chunks are parsed again
JAGE_TEST(client, a_world_state_from_before_the_soft_borders_is_built_again) {
    sc::Project project;
    sc::WorldReport report;
    const jage::test::TempDir world_dir("streaming-state-version", false);
    { const bool held = terrain_world(world_dir, project, report); JAGE_CHECK(held); if (!held) return; }
    std::string error;
    st::BuildOptions options;
    options.state = world_dir.child("state/world.state");
    const auto build = [&] {
        st::BuildResult r;
        JAGE_CHECK(st::build_world_index(project, "world", options, r, error));
        return r;
    };
    const st::BuildResult first = build(), second = build();
    JAGE_CHECK(first.parsed > 0 && first.reused == 0 && second.reused == first.parsed && second.parsed == 0);
    std::vector<std::uint8_t> state;
    { const bool held = p::read_file(options.state, state) && state.size() > 12; JAGE_CHECK(held); if (!held) return; }
    const std::uint32_t before = 13;
    std::memcpy(state.data() + 8, &before, 4);
    JAGE_CHECK(p::write_file(options.state, state));
    const st::BuildResult third = build();
    JAGE_CHECK(third.reused == 0 && third.parsed == first.parsed && third.bytes == first.bytes);
}

JAGE_TEST(client, a_chunk_brings_its_cells_in_section_7_and_a_package_without_them_still_loads) {
    namespace vg = jage::vegetation;
    sc::Project project;
    sc::WorldReport report;
    const jage::test::TempDir world_dir("streaming-client-cells", false);
    { const bool held = terrain_world(world_dir, project, report); JAGE_CHECK(held); if (!held) return; }
    std::string error;
    st::PackResult packed;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    sc::Document w;
    std::vector<sc::Issue> issues;
    { const bool held = w.load(scene_dir(project, "world"), issues); JAGE_CHECK(held); if (!held) return; }
    const std::uint32_t q = w.terrain().samples - 1;
    const std::string own = w.grid().key_of(1, 1), other = w.grid().key_of(2, 1);
    std::vector<std::uint8_t> v3_own, v3_other, v4_own, v4_other;
    { const bool held = read_aligned(st::packed_package_path(project, "world", st::PackageTarget::Client, own), v3_own) && read_aligned(st::packed_package_path(project, "world", st::PackageTarget::Client, other), v3_other); JAGE_CHECK(held); if (!held) return; }
    // one chunk takes cells: its package becomes version 4 with section 7, the others stay version 3 byte for byte and are reused
    std::vector<std::uint32_t> cells(static_cast<std::size_t>(q) * q);
    for (std::size_t i = 0; i < cells.size(); ++i) cells[i] = vg::cell_word(vg::Cell{static_cast<std::uint8_t>(1 + i % 2), static_cast<std::uint8_t>(i % 251), 255, static_cast<std::uint8_t>((i / q) % 2)});
    { const bool held = p::write_file(p::join(scene_dir(project, "world/" + own), "vegetation.cells"), vg::cells_bytes(q, cells)); JAGE_CHECK(held); if (!held) return; }
    st::PackResult again;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, again, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    JAGE_CHECK(again.baked == 1 && again.reused == packed.chunks - 1);
    { const bool held = read_aligned(st::packed_package_path(project, "world", st::PackageTarget::Client, own), v4_own) && read_aligned(st::packed_package_path(project, "world", st::PackageTarget::Client, other), v4_other); JAGE_CHECK(held); if (!held) return; }
    JAGE_CHECK(v4_other == v3_other);
    st::ClientPackage pkg, old;
    { const bool held = st::decode_client_package(v4_own, pkg, error) && pkg.vegetation.head != nullptr; JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    JAGE_CHECK(pkg.header.version == st::kClientPackageVersionCells && pkg.header.sections == 7 && pkg.vegetation.head->quads == q && pkg.terrain.head != nullptr);
    std::vector<std::uint32_t> back;
    JAGE_CHECK(vg::inflate_cells(pkg.vegetation.stream, q, 2, back, error) && back == cells);
    // the package without cells still decodes, and its sections are the ones before
    JAGE_CHECK(st::decode_client_package(v3_own, old, error) && old.header.version == st::kClientPackageVersion && old.header.sections == 6 && old.vegetation.head == nullptr && old.terrain.head != nullptr);
    JAGE_CHECK(old.entities.size() == pkg.entities.size() && std::equal(old.entities.begin(), old.entities.end(), pkg.entities.begin()) && old.terrain.codes.size() == pkg.terrain.codes.size());
    // the cells enter the ring around the chunk and read back
    vg::Resident ring;
    ring.configure(q, 3, 3, 2);
    JAGE_CHECK(ring.admit(1, 1, pkg.vegetation.stream, error) && ring.centre(1, 1, error) && ring.slot_of(1, 1) >= 0);
    std::vector<std::uint32_t> rect;
    JAGE_CHECK(ring.get_cells(1, 1, vg::CellRect{0, 0, q, q}, rect, error) && rect == cells);
    // a warm pack takes the terrain report from the world's state, the cells files in it: no chunk bakes again
    const std::int64_t hour_ago = p::wall_ns() - 3'600'000'000'000;
    std::vector<std::string> stack{scene_dir(project, "world")};
    while (!stack.empty()) {
        const std::string d = stack.back();
        stack.pop_back();
        std::vector<p::FileInfo> list;
        if (!p::list_directory(d, list)) continue;
        for (const p::FileInfo& f : list) {
            if (f.directory) stack.push_back(p::join(d, f.name));
            else JAGE_CHECK(p::set_modified_time(p::join(d, f.name), hour_ago));
        }
    }
    st::PackResult settled, warm;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, settled, error) && st::pack_world(project, "world", st::PackageTarget::Client, 2, warm, error));
    std::printf("  packed again with settled files: %u baked, then %u\n", settled.baked, warm.baked);
    JAGE_CHECK(settled.baked == 0 && warm.baked == 0 && warm.reused == packed.chunks);
    // a section 7 cut short is refused by name
    std::vector<std::uint8_t> bad = v4_own;
    std::uint32_t section_bytes = 0;
    std::memcpy(&section_bytes, bad.data() + 64 + 6 * 16 + 12, 4);
    section_bytes -= 1;
    std::memcpy(bad.data() + 64 + 6 * 16 + 12, &section_bytes, 4);
    JAGE_CHECK(!st::decode_client_package(bad, old, error) && error.find("vegetation section") != std::string::npos);
}

// Bug: the statics were cut out of the read bytes, and the cells, the border ring's holes, the layers and the paint kept views into what the soft borders overwrote.
JAGE_TEST(client, a_chunk_with_static_colliders_hands_over_every_section_as_its_package_holds_it) {
    namespace vg = jage::vegetation;
    using Bytes = std::vector<std::uint8_t>;
    static constexpr auto raw = [](const auto& view) {
        const auto* first = reinterpret_cast<const std::uint8_t*>(view.data());
        return Bytes(first, first + view.size_bytes());
    };
    static constexpr auto ground = [](const st::ClientTerrain& t) { return std::array<Bytes, 7>{raw(std::span(t.head, 1)), raw(t.codes), raw(t.quads), raw(t.apron_holes), raw(t.layers), raw(t.paint), raw(t.blend)}; };
    static constexpr auto plants = [](const st::ClientVegetation& v) { return std::array<Bytes, 2>{raw(std::span(v.head, 1)), raw(v.stream)}; };
    struct Handed : FakeAssets {
        std::array<Bytes, 7> terrain;
        std::array<Bytes, 2> cells;
        std::uint32_t chunk = st::kNoChunk;
    } assets;
    const Pool pool(0);
    sc::Project project;
    sc::WorldReport report;
    const jage::test::TempDir world_dir("streaming-client-every-section", false);
    { const bool held = terrain_world(world_dir, project, report); JAGE_CHECK(held); if (!held) return; }
    std::string error;
    std::vector<sc::Issue> issues;
    sc::Document w;
    JAGE_CHECK(w.load(scene_dir(project, "world"), issues));
    sc::WorldTerrain t = w.terrain();
    t.layer_materials.assign(t.layers.size(), 0);
    for (std::size_t i = 0; i < t.layers.size(); ++i) {
        t.layer_materials[i] = 0x5e1ea5e000318200ull + i;
        jage::physics::MaterialValues v;
        v.friction = 0.1f * static_cast<float>(i + 1);
        jage::physics::bind_material(t.layer_materials[i], v);
    }
    w.set_terrain(t);
    JAGE_CHECK(w.save(issues));
    const std::uint32_t q = w.terrain().samples - 1;
    const std::string key = w.grid().key_of(1, 1), dir = scene_dir(project, "world/" + key);
    // cells that deflate to more than the colliders' bytes, so a move of the sections reaches them
    std::vector<std::uint32_t> cells(static_cast<std::size_t>(q) * q);
    std::uint32_t seed = 1;
    for (std::uint32_t& c : cells) { seed = seed * 1664525u + 1013904223u; c = vg::cell_word(vg::Cell{static_cast<std::uint8_t>(1 + (seed >> 30)), static_cast<std::uint8_t>(seed >> 16), static_cast<std::uint8_t>(seed >> 8 | 1u), 0}); }
    std::vector<std::uint16_t> blend(static_cast<std::size_t>(q) * q, 1 | (200 << 8));
    // a hole at the neighbour's border gives the chunk's ring its cut quads
    std::vector<std::uint8_t> holes((static_cast<std::size_t>(q) * q + 7) / 8, 0);
    for (std::uint32_t z = 0; z < q; ++z) holes[(static_cast<std::size_t>(z) * q + q - 1) >> 3] = static_cast<std::uint8_t>(holes[(static_cast<std::size_t>(z) * q + q - 1) >> 3] | (1u << ((static_cast<std::size_t>(z) * q + q - 1) & 7u)));
    JAGE_CHECK(p::write_file(p::join(dir, "vegetation.cells"), vg::cells_bytes(q, cells)) && p::write_file(p::join(dir, sc::kBlendFile), sc::blend_bytes(q, blend)));
    JAGE_CHECK(p::write_file(p::join(scene_dir(project, "world/" + w.grid().key_of(0, 1)), sc::kHolesFile), sc::holes_bytes(q, holes)));
    st::PackResult packed;
    st::WorldIndex index;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error) && st::WorldIndex::read(packed.index, index, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    Bytes file;
    st::ClientPackage pkg;
    { const bool held = read_aligned(st::packed_package_path(project, "world", st::PackageTarget::Client, key), file) && st::decode_client_package(file, pkg, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    { const bool held = !pkg.statics.empty() && pkg.terrain.head != nullptr && pkg.vegetation.head != nullptr; JAGE_CHECK(held); if (!held) return; }
    JAGE_CHECK(!pkg.terrain.apron_holes.empty() && !pkg.terrain.layers.empty() && !pkg.terrain.paint.empty() && !pkg.terrain.blend.empty());
    const std::array<Bytes, 7> terrain = ground(pkg.terrain);
    const std::array<Bytes, 2> stream = plants(pkg.vegetation);
    PathReader files;
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) files.paths.push_back(st::packed_package_path(project, "world", st::PackageTarget::Client, index.name(c)));
    assets.bound = true;
    assets.chunk = index.find(key);
    st::ChunkAssets table = assets.table();
    table.terrain = [](void* c, std::uint32_t chunk, const st::ClientTerrain& view) { Handed& h = *static_cast<Handed*>(static_cast<FakeAssets*>(c)); if (chunk == h.chunk) h.terrain = ground(view); };
    table.vegetation = [](void* c, std::uint32_t chunk, const st::ClientVegetation& view) { Handed& h = *static_cast<Handed*>(static_cast<FakeAssets*>(c)); if (chunk == h.chunk) h.cells = plants(view); };
    e::World world;
    st::Residency residency;
    residency.set_chunk_assets(table);
    st::ResidencyProfile profile = st::ResidencyProfile::client();
    profile.late = st::LatePolicy::Wait;
    JAGE_CHECK(residency.attach(world, index, files.reader(), profile, error));
    const e::Entity source = world.create<sc::Transform, st::StreamingSource>();
    world.get<sc::Transform>(source)->position = {768, 0, 768};
    sc::TransformSystem transforms;
    (void)transforms.update(world);
    std::uint64_t tick = 0;
    const std::int64_t t0 = p::monotonic_ns();
    while (assets.chunk != st::kNoChunk && !residency.activated(assets.chunk) && p::monotonic_ns() - t0 < 30'000'000'000LL) { residency.update(world, tick); residency.commit(world, tick); ++tick; p::sleep_ns(1'000'000); }
    { const bool held = assets.chunk != st::kNoChunk && residency.activated(assets.chunk); JAGE_CHECK(held); if (!held) return; }
    static constexpr const char* kNames[7] = {"head", "codes", "quads", "apron holes", "layers", "paint", "soft borders"};
    for (std::size_t i = 0; i < terrain.size(); ++i) {
        if (assets.terrain[i] != terrain[i]) std::printf("  the terrain's %s differ from the package's\n", kNames[i]);
        JAGE_CHECK(assets.terrain[i] == terrain[i]);
    }
    std::printf("  statics %zu bytes, cells %zu\n", pkg.statics.size(), stream[1].size());
    JAGE_CHECK(assets.cells == stream);
}

// A refreshed chunk hands its cells over again, as it does its terrain, and a swapped one keeps the new cells when its old half goes.
JAGE_TEST(client, a_refreshed_chunk_hands_its_cells_over_again_and_a_swapped_one_keeps_them) {
    namespace vg = jage::vegetation;
    // the player's side: a chunk's cells into the ring with its package, out of it with the release of the unit that held them
    struct Cells : FakeAssets {
        vg::Resident ring;
        const st::WorldIndex* index = nullptr;
        std::uint32_t handed = 0, old_halves = 0;
        static Cells& of(void* c) { return *static_cast<Cells*>(static_cast<FakeAssets*>(c)); }
    };
    const Pool pool(0);
    sc::Project project;
    sc::WorldReport report;
    const jage::test::TempDir world_dir("streaming-client-cells-refresh", false);
    { const bool held = terrain_world(world_dir, project, report); JAGE_CHECK(held); if (!held) return; }
    const std::string own = "world/001_001";
    {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(scene_dir(project, own), issues));
        doc.create("lamp", {}).components["StreamingTestClientOnly"] = j::Value(j::Object{{"glow", j::Value(2.0)}});
        JAGE_CHECK(doc.save(scene_dir(project, own), issues));
    }
    const std::uint32_t q = (jage::test::sanitized() ? 65u : 513u) - 1;
    std::vector<std::uint32_t> cells(static_cast<std::size_t>(q) * q, vg::cell_word(vg::Cell{1, 200, 255, 0}));
    JAGE_CHECK(p::write_file(p::join(scene_dir(project, own), "vegetation.cells"), vg::cells_bytes(q, cells)));
    st::PackResult packed;
    std::string error;
    st::WorldIndex index;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error) && st::WorldIndex::read(packed.index, index, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    PathReader files;
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) files.paths.push_back(st::packed_package_path(project, "world", st::PackageTarget::Client, index.name(c)));
    Cells assets;
    assets.bound = true;
    assets.index = &index;
    assets.ring.configure(q, 3, 3, 2);
    st::ChunkAssets table = assets.table();
    table.vegetation = [](void* c, std::uint32_t chunk, const st::ClientVegetation& view) {
        Cells& a = Cells::of(c);
        std::string why;
        const st::ChunkRecord& r = a.index->record(chunk);
        a.handed += a.ring.admit(r.x, r.z, view.stream, why) ? 1u : 0u;
    };
    table.release = [](void* c, std::uint32_t unit) {
        Cells& a = Cells::of(c);
        const std::uint32_t chunk = st::ground_chunk(unit, a.index->chunk_count());
        a.old_halves += unit >= a.index->unit_count() ? 1u : 0u;
        if (chunk != st::kNoChunk) a.ring.evict(a.index->record(chunk).x, a.index->record(chunk).z);
    };
    e::World world;
    st::Residency residency;
    residency.set_chunk_assets(table);
    st::ResidencyProfile profile = st::ResidencyProfile::client();
    profile.late = st::LatePolicy::Wait;  // the tick is the clock here
    JAGE_CHECK(residency.attach(world, index, files.reader(), profile, error));
    const e::Entity source = world.create<sc::Transform, st::StreamingSource>();
    world.get<sc::Transform>(source)->position = {768, 0, 768};
    sc::TransformSystem transforms;
    (void)transforms.update(world);
    const std::uint32_t unit = index.find("001_001");
    std::uint64_t tick = 0;
    const std::int64_t t0 = p::monotonic_ns();
    while (unit != st::kNoChunk && !residency.activated(unit) && p::monotonic_ns() - t0 < 30'000'000'000LL) { residency.update(world, tick); residency.commit(world, tick); ++tick; p::sleep_ns(1'000'000); }
    { const bool held = unit != st::kNoChunk && residency.activated(unit); JAGE_CHECK(held); if (!held) return; }
    const std::uint32_t before = assets.handed, terrains = assets.terrains;
    JAGE_CHECK(residency.refresh(world, unit, tick, error));
    std::printf("  cells handed over %u times, %u after the refresh; terrain %u and %u\n", before, assets.handed, terrains, assets.terrains);
    JAGE_CHECK(before == 1 && assets.handed == 2 && assets.terrains == terrains + 1 && assets.ring.streamed(1, 1));
    // a release with other cells in the same chunk: the new ones are in before the old half is released
    std::fill(cells.begin(), cells.end(), vg::cell_word(vg::Cell{1, 90, 255, 0}));
    JAGE_CHECK(p::write_file(p::join(scene_dir(project, own), "vegetation.cells"), vg::cells_bytes(q, cells)));
    st::WorldIndex next;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error) && st::WorldIndex::read(packed.index, next, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    std::vector<std::uint32_t> changed;
    JAGE_CHECK(residency.swap_packages(world, next, files.reader(), tick, changed, error) && changed.size() == 1 && changed[0] == unit && residency.swapping(unit) && rows_are_kept(world));
    const std::int64_t t1 = p::monotonic_ns();
    while (assets.old_halves == 0 && p::monotonic_ns() - t1 < 30'000'000'000LL) { residency.update(world, tick); residency.commit(world, tick); ++tick; p::sleep_ns(1'000'000); }
    std::vector<std::uint32_t> rect;
    const bool in_ring = assets.ring.streamed(1, 1) && assets.ring.centre(1, 1, error) && assets.ring.get_cells(1, 1, vg::CellRect{0, 0, q, q}, rect, error);
    std::printf("  after the swap: %u old halves released, cells %s the ring\n", assets.old_halves, in_ring ? "in" : "out of");
    JAGE_CHECK(assets.old_halves == 1 && assets.handed == 3 && in_ring && rect == cells);
    // a layer's unit holds no ground either
    JAGE_CHECK(st::ground_chunk(unit, 9) == unit && st::ground_chunk(9 + unit, 9) == st::kNoChunk);
}

JAGE_TEST(client, the_client_builds_every_chunks_terrain_on_the_decode_job_bit_for_bit_as_the_server_package_gives_physics) {
    sc::Project project;
    sc::WorldReport report;
    const jage::test::TempDir world_dir("streaming-client-terrain-equal", false);
    { const bool held = terrain_world(world_dir, project, report); JAGE_CHECK(held); if (!held) return; }
    std::string error;
    st::PackResult client, server;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 0, client, error) && st::pack_world(project, "world", st::PackageTarget::Server, 0, server, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    sc::WorldGrid grid;
    grid.cell = 512;
    grid.count_x = grid.count_z = 3;
    std::uint64_t samples = 0, differing = 0, client_bytes = 0, terrain_bytes = 0, static_bytes = 0;
    std::uint32_t chunks = 0, holes_equal = 0, with_holes = 0;
    std::vector<double> job_ms, terrain_ms, server_ms;
    std::uint64_t old_terrain_bytes = 0;
    for (std::uint32_t k = 0; k < 9; ++k) {
        const std::string key = grid.key_of(k % 3, k / 3);
        std::vector<std::uint8_t> cbytes, sbytes;
        st::ClientPackage cpkg;
        st::ServerPackage spkg;
        const bool read = p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Client, key), cbytes) && p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Server, key), sbytes) &&
                          st::decode_server_package(sbytes, spkg, error);
        JAGE_CHECK(read);
        if (!read) continue;
        // the decode job: the package checked, the statics decoded, the block made
        const std::int64_t t0 = p::monotonic_ns();
        st::ServerPackage statics;
        std::vector<std::uint8_t> statics_bytes;
        bool ok = st::decode_client_package(cbytes, cpkg, error);
        if (ok && !cpkg.statics.empty()) {
            statics_bytes.assign(cpkg.statics.begin(), cpkg.statics.end());
            ok = st::decode_server_package(statics_bytes, statics, error);
        }
        jage::physics::PreparedBlock cblock, sblock, alone;
        bool restored = false, server_restored = false, alone_restored = false;
        ok = ok && st::prepare_client_block(cpkg, statics, k, cblock, restored, error);
        job_ms.push_back(static_cast<double>(p::monotonic_ns() - t0) / 1e6);
        const std::int64_t t1 = p::monotonic_ns();
        ok = ok && st::prepare_client_block(cpkg, st::ServerPackage{}, k, alone, alone_restored, error);
        terrain_ms.push_back(static_cast<double>(p::monotonic_ns() - t1) / 1e6);
        const std::int64_t t2 = p::monotonic_ns();
        ok = ok && st::prepare_package_block(spkg, k, sblock, server_restored, error) && server_restored;
        server_ms.push_back(static_cast<double>(p::monotonic_ns() - t2) / 1e6);
        // what section 5 carried for the terrain before section 6: the heightfield section and the terrain's saved shape
        old_terrain_bytes += sizeof(sc::HeightsHead) + sizeof(st::TerrainHead) + ((spkg.holes.size() + 3) & ~std::size_t{3}) + sizeof(st::StableEntry) + (spkg.shapes.size() - statics.shapes.size());
        JAGE_CHECK(ok);
        if (!ok) { std::printf("  %s: %s\n", key.c_str(), error.c_str()); continue; }
        ++chunks;
        client_bytes += cbytes.size();
        terrain_bytes += cpkg.terrain_bytes;
        static_bytes += cpkg.statics.size();
        // every sample's decoded height, bit for bit
        const std::uint32_t s = cpkg.terrain.head->samples;
        for (std::uint32_t z = 0; z < s; ++z)
            for (std::uint32_t x = 0; x < s; ++x) {
                float a = 0, b = 0;
                const bool both = jage::physics::static_block_terrain_height(cblock, x, z, a) && jage::physics::static_block_terrain_height(sblock, x, z, b);
                ++samples;
                differing += both && std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b) ? 0u : 1u;
            }
        // the same holes
        std::vector<float> heights;
        std::vector<std::uint8_t> holes;
        jage::physics::StaticTerrain desc;
        st::client_terrain_desc(cpkg.terrain, heights, holes, desc);
        with_holes += spkg.holes.empty() ? 0u : 1u;
        holes_equal += holes.size() == spkg.holes.size() && std::equal(holes.begin(), holes.end(), spkg.holes.begin()) ? 1u : 0u;
        JAGE_CHECK(cblock.bodies() == sblock.bodies() && (cpkg.statics.empty() || restored));
    }
    std::sort(job_ms.begin(), job_ms.end());
    std::sort(terrain_ms.begin(), terrain_ms.end());
    std::sort(server_ms.begin(), server_ms.end());
    std::printf("    %u chunks, %llu samples, %llu differ; holes equal in %u (%u with holes); client packages %llu bytes, section 6 %llu, section 5 %llu\n", chunks, static_cast<unsigned long long>(samples),
                static_cast<unsigned long long>(differing), holes_equal, with_holes, static_cast<unsigned long long>(client_bytes), static_cast<unsigned long long>(terrain_bytes), static_cast<unsigned long long>(static_bytes));
    if (!job_ms.empty())
        std::printf("    decode job: median %.2f ms, max %.2f ms; the terrain alone: median %.2f ms, max %.2f ms; the server's block restored with its terrain: median %.2f ms, max %.2f ms; the terrain in section 5 before: %llu bytes\n",
                    job_ms[job_ms.size() / 2], job_ms.back(), terrain_ms[terrain_ms.size() / 2], terrain_ms.back(), server_ms[server_ms.size() / 2], server_ms.back(), static_cast<unsigned long long>(old_terrain_bytes));
    JAGE_CHECK(chunks == 9 && differing == 0 && holes_equal == 9 && with_holes == 2);
}

// A 6 x 4 hole inside chunk 001_001 and one on the +x edge of 000_001: the shape the client builds from section 6 saves to the
// bytes of the server's, so the neighbours' cut quads in the physics apron travel with the client's terrain
JAGE_TEST(client, a_6_by_4_hole_and_a_hole_on_a_chunk_border_give_the_client_the_servers_shape_bytes) {
    sc::Project project;
    sc::WorldReport report;
    const jage::test::TempDir world_dir("streaming-client-hole-ring", false);
    { const bool held = terrain_world(world_dir, project, report); JAGE_CHECK(held); if (!held) return; }
    sc::WorldGrid grid;
    grid.cell = 512;
    grid.count_x = grid.count_z = 3;
    std::string error;
    std::uint32_t q = 0;
    {
        std::vector<std::uint8_t> bytes;
        sc::HeightsHead hh;
        const bool held = p::read_file(p::join(scene_dir(project, "world/" + grid.key_of(1, 1)), std::string(sc::kTerrainFile)), bytes) && sc::check_heights(bytes, hh, error);
        JAGE_CHECK(held);
        if (!held) return;
        q = hh.samples - 1;
    }
    for (std::uint32_t k = 0; k < 9; ++k) (void)p::remove_file(p::join(scene_dir(project, "world/" + grid.key_of(k % 3, k / 3)), std::string(sc::kHolesFile)));
    std::vector<std::uint8_t> inside(static_cast<std::size_t>(q) * q, 0), border(static_cast<std::size_t>(q) * q, 0);
    for (std::uint32_t z = 20; z < 24; ++z) for (std::uint32_t x = 30; x < 36; ++x) inside[z * q + x] = 1;
    for (std::uint32_t z = 20; z < 24; ++z) for (std::uint32_t x = q - 3; x < q; ++x) border[z * q + x] = 1;
    JAGE_CHECK(p::write_file(p::join(scene_dir(project, "world/" + grid.key_of(1, 1)), std::string(sc::kHolesFile)), sc::holes_bytes(q, inside)));
    JAGE_CHECK(p::write_file(p::join(scene_dir(project, "world/" + grid.key_of(0, 1)), std::string(sc::kHolesFile)), sc::holes_bytes(q, border)));
    st::PackResult client, server;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 0, client, error) && st::pack_world(project, "world", st::PackageTarget::Server, 0, server, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    std::uint32_t equal = 0, ringed = 0;
    for (std::uint32_t k = 0; k < 9; ++k) {
        const std::string key = grid.key_of(k % 3, k / 3);
        std::vector<std::uint8_t> cbytes, sbytes, statics_bytes, csaved, ssaved;
        st::ClientPackage cpkg;
        st::ServerPackage spkg, statics;
        bool ok = p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Client, key), cbytes) && p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Server, key), sbytes) &&
                  st::decode_server_package(sbytes, spkg, error) && st::decode_client_package(cbytes, cpkg, error);
        if (ok && !cpkg.statics.empty()) { statics_bytes.assign(cpkg.statics.begin(), cpkg.statics.end()); ok = st::decode_server_package(statics_bytes, statics, error); }
        jage::physics::PreparedBlock cblock, sblock;
        bool restored = false, server_restored = false;
        ok = ok && st::prepare_client_block(cpkg, statics, k, cblock, restored, error) && st::prepare_package_block(spkg, k, sblock, server_restored, error) && jage::physics::save_static_block(cblock, csaved, error) &&
             jage::physics::save_static_block(sblock, ssaved, error);
        JAGE_CHECK(ok);
        if (!ok) { std::printf("  %s: %s\n", key.c_str(), error.c_str()); continue; }
        ringed += cpkg.terrain.apron_holes.empty() ? 0u : 1u;
        equal += csaved == ssaved ? 1u : 0u;
        if (csaved != ssaved) std::printf("    %s: client shape %zu bytes, server %zu, sha %s / %s\n", key.c_str(), csaved.size(), ssaved.size(), jage::core::sha256(csaved).hex().substr(0, 16).c_str(), jage::core::sha256(ssaved).hex().substr(0, 16).c_str());
    }
    std::printf("    %u of 9 chunks save the server's shape bytes; %u carry neighbours' cut quads in their apron\n", equal, ringed);
    JAGE_CHECK(equal == 9u && ringed >= 1u);
}

// The land under the clouds: a client reads it from its pack, a server from the world in memory, an editor builds it again after an edit.
JAGE_TEST(client, the_land_under_the_clouds_is_one_for_a_client_a_server_and_an_edited_world) {
    sc::Project project;
    sc::WorldReport report;
    const jage::test::TempDir world_dir("streaming-clouds-land", false);
    { const bool held = terrain_world(world_dir, project, report); JAGE_CHECK(held); if (!held) return; }
    std::string error;
    st::PackResult packed;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    std::vector<std::uint8_t> client, server;
    st::MemoryWorld memory;
    st::FarTerrain far;
    JAGE_CHECK(p::read_file(st::far_terrain_path(project, "world"), client) && st::bake_memory_world(project, "world", memory, error, &server) && st::read_far_terrain(client, far, error));
    JAGE_CHECK(!client.empty() && client == server);
    sc::WorldGrid grid;
    grid.cell = 512;
    grid.count_x = grid.count_z = 3;
    st::LandHeights land = st::land_heights(far, grid);
    const std::uint32_t last = 3 * (far.head.tile_samples - 1);
    JAGE_CHECK(land.width == last / st::kFarStride + 1 && land.depth == land.width && land.step == 512.0 * st::kFarStride / (far.head.tile_samples - 1) && land.x == far.head.origin_x && land.z == far.head.origin_z);
    const std::shared_ptr<const jage::weather::CloudGround> ground = st::read_cloud_ground(client, grid, error), found = st::project_cloud_ground(project, "world", error);
    JAGE_CHECK(ground != nullptr && found != nullptr && ground->key == found->key && ground->highest > ground->lowest);
    if (ground == nullptr) return;
    std::uint16_t most = 0;
    for (const std::uint16_t c : land.codes) most = std::max(most, c);
    JAGE_CHECK(ground->highest == static_cast<float>(land.base + land.quantum * most));
    // an edit that changes nothing builds nothing; a hill over a corner is the highest ground after it
    jage::ecs::World world;
    jage::weather::set_cloud_ground(world, ground);
    st::LiveCloudGround live;
    live.start(land);
    live.edit(0, 0, last, last, [&](std::uint32_t x, std::uint32_t z, std::uint16_t& code) { code = land.codes[static_cast<std::size_t>(z / st::kFarStride) * land.width + x / st::kFarStride]; return true; });
    JAGE_CHECK(live.settled() && jage::weather::cloud_ground(world) == ground);
    constexpr std::uint16_t raised = 65535;
    JAGE_CHECK(most < raised);
    live.edit(0, 0, 2 * st::kFarStride, 2 * st::kFarStride, [&](std::uint32_t, std::uint32_t, std::uint16_t& code) { code = raised; return true; });
    JAGE_CHECK(!live.settled());
    for (int i = 0; i < 2000 && !live.settled(); ++i) { live.frame(world); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    live.frame(world);
    const std::shared_ptr<const jage::weather::CloudGround> after = jage::weather::cloud_ground(world);
    if (after != nullptr) std::printf("    highest ground %.2f m, %.2f m at %.1f after the hill\n", static_cast<double>(ground->highest), static_cast<double>(after->highest), after->highest_at[0]);
    JAGE_CHECK(after != nullptr && after != ground && after->highest == static_cast<float>(land.base + land.quantum * raised) && after->highest_at[0] <= land.x + 2 * land.step);
    jage::weather::set_cloud_ground(world, nullptr);
    JAGE_CHECK(jage::weather::cloud_ground(world) == nullptr);
}

JAGE_TEST(client, the_far_terrain_holds_every_chunks_codes_at_stride_16_and_is_reused_when_nothing_changed) {
    sc::Project project;
    sc::WorldReport report;
    const jage::test::TempDir world_dir("streaming-client-far", false);
    { const bool held = terrain_world(world_dir, project, report); JAGE_CHECK(held); if (!held) return; }
    std::string error;
    st::PackResult first;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, first, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    JAGE_CHECK(first.far.terrain && first.far.baked && !first.far.reused && first.far.tiles == 1);
    std::vector<std::uint8_t> bytes;
    st::FarTerrain far;
    { const bool held = p::read_file(st::far_terrain_path(project, "world"), bytes) && st::read_far_terrain(bytes, far, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    sc::WorldGrid grid;
    grid.cell = 512;
    grid.count_x = grid.count_z = 3;
    const std::uint32_t s = far.head.tile_samples, q = s - 1, last = 3 * q;
    JAGE_CHECK(far.head.count_x == 1 && far.head.count_z == 1 && far.head.layers == 8 && far.head.cell == 512.0 * 16 * 512.0 / q);
    std::vector<std::vector<std::uint8_t>> packages(9);
    std::vector<st::ClientPackage> views(9);
    for (std::uint32_t k = 0; k < 9; ++k) {
        const bool held = p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Client, grid.key_of(k % 3, k / 3)), packages[k]) && st::decode_client_package(packages[k], views[k], error) &&
                          views[k].terrain.head != nullptr;
        JAGE_CHECK(held);
        if (!held) return;
    }
    // every far sample on the grid is the chunk's code at its tile sample; past the grid the edge's
    std::uint64_t compared = 0, equal = 0, quads = 0, quads_equal = 0, clamped = 0, clamped_equal = 0;
    const auto code_at = [&](std::int64_t g, std::int64_t h) {
        const std::uint32_t gx = static_cast<std::uint32_t>(std::clamp<std::int64_t>(g, 0, last)), gz = static_cast<std::uint32_t>(std::clamp<std::int64_t>(h, 0, last));
        const std::uint32_t cx = std::min(gx / q, 2u), cz = std::min(gz / q, 2u);
        const st::ClientTerrain& t = views[cz * 3 + cx].terrain;
        return t.codes[static_cast<std::size_t>(gz - cz * q + 2) * (s + 4) + gx - cx * q + 2];
    };
    for (std::uint32_t j = 0; j < st::kFarSamples + 2; ++j)
        for (std::uint32_t i = 0; i < st::kFarSamples + 2; ++i) {
            const std::int64_t gx = (static_cast<std::int64_t>(i) - 1) * st::kFarStride, gz = (static_cast<std::int64_t>(j) - 1) * st::kFarStride;
            const std::uint16_t v = far.codes[0][static_cast<std::size_t>(j) * (st::kFarSamples + 2) + i];
            const bool inside = gx >= 0 && gz >= 0 && gx <= last && gz <= last;
            (inside ? compared : clamped) += 1;
            (inside ? equal : clamped_equal) += v == code_at(gx, gz) ? 1u : 0u;
        }
    for (std::uint32_t j = 1; j < st::kFarSamples + 1; ++j)
        for (std::uint32_t i = 1; i < st::kFarSamples + 1; ++i) {
            const std::int64_t gx = (static_cast<std::int64_t>(i) - 1) * st::kFarStride + 8, gz = (static_cast<std::int64_t>(j) - 1) * st::kFarStride + 8;
            if (gx >= last || gz >= last) continue;
            const std::uint32_t cx = static_cast<std::uint32_t>(gx) / q, cz = static_cast<std::uint32_t>(gz) / q;
            const std::uint8_t c = views[cz * 3 + cx].terrain.quads[static_cast<std::size_t>(gz - cz * q + 1) * (s + 1) + static_cast<std::size_t>(gx - cx * q + 1)];
            if (c == jage::terrain::kCutQuad) continue;
            ++quads;
            quads_equal += far.quads[0][static_cast<std::size_t>(j) * (st::kFarSamples + 1) + i] == c ? 1u : 0u;
        }
    std::printf("    far terrain %llu bytes: %llu samples on the grid (%llu equal), %llu past it (%llu equal), %llu quads (%llu equal), baked in %.3f s\n", static_cast<unsigned long long>(first.far.bytes),
                static_cast<unsigned long long>(compared), static_cast<unsigned long long>(equal), static_cast<unsigned long long>(clamped), static_cast<unsigned long long>(clamped_equal),
                static_cast<unsigned long long>(quads), static_cast<unsigned long long>(quads_equal), first.far.seconds);
    JAGE_CHECK(compared > 0 && equal == compared && clamped_equal == clamped && quads > 0 && quads_equal == quads);
    // nothing changed: reused; one corner chunk's paint changed: the file and the four client packages whose surface reads it
    st::PackResult second;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, second, error) && second.far.reused && !second.far.baked && second.baked == 0);
    const std::string paint_path = p::join(scene_dir(project, "world/" + grid.key_of(0, 0)), "terrain.paint");
    std::vector<std::uint8_t> paint_file;
    std::span<const std::uint8_t> paint;
    JAGE_CHECK(p::read_file(paint_path, paint_file) && sc::check_paint(paint_file, q, 8, paint, error));
    std::vector<std::uint8_t> repainted(paint.begin(), paint.end());
    repainted[static_cast<std::size_t>(q / 2) * q + q / 2] = static_cast<std::uint8_t>((repainted[static_cast<std::size_t>(q / 2) * q + q / 2] + 1) % 8);
    JAGE_CHECK(p::write_file(paint_path, sc::paint_bytes(q, repainted)));
    st::PackResult third;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, third, error));
    std::printf("    unchanged: far %s, %u packages baked; one paint quad of %s: far %s, %u baked, %u reused\n", second.far.reused ? "reused" : "baked", second.baked, grid.key_of(0, 0).c_str(), third.far.baked ? "baked" : "reused", third.baked,
                third.reused);
    JAGE_CHECK(third.far.baked && third.baked == 4 && third.reused == 5);
    // the file from one tile's files and the one before is the file from every tile's
    const std::string far_file = st::far_terrain_path(project, "world");
    std::vector<std::uint8_t> partly, whole;
    st::PackResult fourth;
    JAGE_CHECK(p::read_file(far_file, partly) && p::remove_file(far_file) && st::pack_world(project, "world", st::PackageTarget::Client, 2, fourth, error) && p::read_file(far_file, whole));
    std::printf("    tiles read for the far terrain: %u at first, %u after one paint quad, %u without the file; %s\n", first.far.read, third.far.read, fourth.far.read, third.times.c_str());
    JAGE_CHECK(first.far.read == 9 && third.far.read == 1 && fourth.far.read == 9 && partly == whole);
    // a pack told to stop ends as stopped, whatever part it is in
    std::atomic<bool> stop{true};
    st::PackResult fifth;
    JAGE_CHECK(!st::pack_world(project, "world", st::PackageTarget::Client, 2, fifth, error, 0, &stop) && error == "stopped");
}

// The server keeps a collider under an entity with state and no body in its static block, and a trigger as a row: the client's
// statics are the server's records byte for byte and hold no row.
JAGE_TEST(client, the_client_statics_are_the_servers_under_state_without_a_body_and_without_triggers) {
    sc::Project project;
    std::uint32_t k = 0;
    const jage::test::TempDir world_dir("streaming-client-statics-state", false);
    { const bool held = client_world(world_dir, 0, project, &k); JAGE_CHECK(held); if (!held) return; }
    const std::string dir = scene_dir(project, "world/" + grid64().key_of(k % 2, k / 2));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(dir, issues));
    const jage::schema::Type* collider = jage::schema::find_type("Collider");
    const jage::schema::Type* transform = jage::schema::find_type("Transform");
    JAGE_CHECK(collider != nullptr && transform != nullptr);
    if (collider == nullptr || transform == nullptr) return;
    const sc::LocalId root = doc.roots().front();
    doc.find(root)->components["Enabled"] = j::Value(j::Object{{"value", j::Value(true)}});
    sc::Entity& ledge = doc.create("ledge", root);
    ledge.components["Transform"] = jage::schema::to_json(*transform, transform->defaults);
    ledge.components["Collider"] = jage::schema::to_json(*collider, collider->defaults);
    const std::uint64_t ledge_stable = ledge.stable;
    sc::Entity& trigger = doc.create("trigger", {});
    trigger.components["Transform"] = jage::schema::to_json(*transform, transform->defaults);
    j::Value volume = jage::schema::to_json(*collider, collider->defaults);
    volume.set("trigger", j::Value(true));
    trigger.components["Collider"] = volume;
    JAGE_CHECK(doc.save(dir, issues));
    std::vector<std::uint8_t> client, server;
    st::ClientStats cs;
    st::PackageStats ss;
    { const bool held = bake(project, k % 2, k / 2, client, cs); JAGE_CHECK(held); if (!held) return; }
    JAGE_CHECK(st::bake_server_chunk(project, dir, grid64(), k % 2, k / 2, server, ss, issues));
    st::ClientPackage pkg;
    st::ServerPackage full, ground;
    std::string error;
    { const bool held = st::decode_client_package(client, pkg, error) && st::decode_server_package(server, full, error) && !pkg.statics.empty(); JAGE_CHECK(held); if (!held) return; }
    const std::vector<std::uint8_t> copy(pkg.statics.begin(), pkg.statics.end());
    { const bool held = st::decode_server_package(copy, ground, error); JAGE_CHECK(held); if (!held) return; }
    const st::StableEntry* at = full.find(ledge_stable);
    JAGE_CHECK(at != nullptr && at->kind == static_cast<std::uint32_t>(st::StableKind::Static));
    JAGE_CHECK(ground.header.rows == 0 && ground.statics.size() == full.statics.size());
    JAGE_CHECK(ground.statics.size() == full.statics.size() && std::memcmp(ground.statics.data(), full.statics.data(), full.statics.size_bytes()) == 0);
}

// Bug: a chunk's bake dropped Enabled, and an object switched on again lost its collider on the client.
JAGE_TEST(client, what_enabled_switches_off_loads_disabled_and_its_collider_is_no_static_on_either_side) {
    sc::Project project;
    std::uint32_t k = 0;
    const jage::test::TempDir world_dir("streaming-client-enabled", false);
    { const bool held = client_world(world_dir, 0, project, &k); JAGE_CHECK(held); if (!held) return; }
    const std::string dir = scene_dir(project, "world/" + grid64().key_of(k % 2, k / 2));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(dir, issues));
    const auto defaults = [](const char* type) { const jage::schema::Type* t = jage::schema::find_type(type); JAGE_CHECK(t != nullptr); return t != nullptr ? jage::schema::to_json(*t, t->defaults) : j::Value(); };
    // a group that is off and one that was switched on again, each with a drawn child that collides
    std::uint64_t group[2] = {}, child[2] = {};
    for (int on = 0; on < 2; ++on) {
        sc::Entity& g = doc.create("group", {});
        const sc::LocalId parent = g.id;
        group[on] = g.stable;
        g.components["Transform"] = defaults("Transform");
        g.components["Collider"] = defaults("Collider");
        g.components["Enabled"] = j::Value(j::Object{{"value", j::Value(on == 1)}});
        sc::Entity& c = doc.create("child", parent);
        child[on] = c.stable;
        c.components["Transform"] = defaults("Transform");
        c.components["Collider"] = defaults("Collider");
        c.components["StreamingTestClientOnly"] = j::Value(j::Object{{"glow", j::Value(2.0)}});
    }
    JAGE_CHECK(doc.save(dir, issues));
    std::vector<std::uint8_t> client, server;
    st::ClientStats cs;
    st::PackageStats ss;
    { const bool held = bake(project, k % 2, k / 2, client, cs) && st::bake_server_chunk(project, dir, grid64(), k % 2, k / 2, server, ss, issues); JAGE_CHECK(held); if (!held) return; }
    st::ClientPackage pkg;
    st::ServerPackage full, ground;
    std::string error;
    { const bool held = st::decode_client_package(client, pkg, error) && st::decode_server_package(server, full, error) && !pkg.statics.empty(); JAGE_CHECK(held); if (!held) return; }
    const std::vector<std::uint8_t> copy(pkg.statics.begin(), pkg.statics.end());
    { const bool held = st::decode_server_package(copy, ground, error); JAGE_CHECK(held); if (!held) return; }
    e::World drawn, simulated;
    std::vector<e::Entity> rows;
    JAGE_CHECK(st::commit_client_package(drawn, pkg, rows, error) && st::commit_server_package(simulated, full, rows, error));
    const auto is_static = [](const st::ServerPackage& in, std::uint64_t stable) { const st::StableEntry* at = in.find(stable); return at != nullptr && at->kind == static_cast<std::uint32_t>(st::StableKind::Static); };
    for (int on = 0; on < 2; ++on) {
        const e::Entity row = e::find_stable(drawn, child[on]);
        JAGE_CHECK(row.valid() && drawn.enabled(row) == (on == 1));
        for (const std::uint64_t stable : {group[on], child[on]}) JAGE_CHECK(is_static(full, stable) == (on == 1) && is_static(ground, stable) == (on == 1));
    }
    // both keep what is off as entities with their colliders: the game can switch them on
    for (const std::uint64_t stable : {group[0], child[0]}) { const e::Entity row = e::find_stable(drawn, stable); JAGE_CHECK(row.valid() && !drawn.enabled(row) && drawn.has<jage::physics::Collider>(row)); }
    for (const std::uint64_t stable : {group[0], child[0]}) { const e::Entity row = e::find_stable(simulated, stable); JAGE_CHECK(row.valid() && !simulated.enabled(row)); }
}

namespace {
constexpr std::uint64_t kGravel = 0x5e1ea5e000383500ull;

// A box as wide as `size`, over the prefab `held` when one is named.
bool write_prefab(sc::Project& project, const std::string& name, double size, const char* held = nullptr) {
    sc::Document doc;
    std::vector<sc::Issue> issues;
    std::string error;
    doc.set_kind(sc::DocumentKind::Prefab);
    const sc::LocalId root = doc.create(name, {}).id;
    sc::Entity& box = *doc.find(root);
    box.components["Transform"] = j::Value(j::Object{});
    box.components["Collider"] = j::Value(j::Object{{"size", j::Value(j::Array{j::Value(size), j::Value(1.0), j::Value(1.0)})}});
    if (held != nullptr) {
        sc::Entity& below = doc.create("Held", root);
        below.components["Transform"] = j::Value(j::Object{});
        below.prefab = std::make_unique<sc::PrefabInstance>();
        below.prefab->path = held;
    }
    const auto& all = project.documents();
    const bool there = std::any_of(all.begin(), all.end(), [&](const sc::DocumentEntry& d) { return d.name == name; });
    const bool ok = (there || (project.add_document(name, "prefab", false, false, &error) && project.save(error))) && project.save_document(name, doc, issues, error);
    if (!ok) std::printf("  %s: %s\n", name.c_str(), error.c_str());
    return ok;
}

std::string cell_dir(const sc::Project& project, std::uint32_t k) { return scene_dir(project, "world/" + grid64().key_of(k % 2, k / 2)); }

// An object of the chunk with a collider's material, or one that stands for `prefab`.
bool place(const sc::Project& project, std::uint32_t k, const char* prefab, std::uint64_t material = 0) {
    sc::Document chunk;
    std::vector<sc::Issue> issues;
    if (!chunk.load(cell_dir(project, k), issues)) return false;
    sc::Entity& e = chunk.create("Placed", {});
    e.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(64.0 * (k % 2) + 32), j::Value(2.0), j::Value(64.0 * (k / 2) + 32)})}});
    if (prefab != nullptr) {
        e.prefab = std::make_unique<sc::PrefabInstance>();
        e.prefab->path = prefab;
    } else {
        char id[17];
        std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(material));
        e.components["Collider"] = j::Value(j::Object{{"material", j::Value(std::string(id))}});
    }
    return chunk.save(cell_dir(project, k), issues, false);
}

bool unplace(const sc::Project& project, std::uint32_t k) {
    sc::Document chunk;
    std::vector<sc::Issue> issues;
    if (!chunk.load(cell_dir(project, k), issues)) return false;
    for (const sc::LocalId id : chunk.all()) if (const sc::Entity* e = chunk.find(id); e != nullptr && e->name == "Placed") { chunk.destroy(id); break; }
    return chunk.save(cell_dir(project, k), issues, false);
}

// The project's one physics material, bound as a project's load binds it.
bool write_gravel(const sc::Project& project, float friction) {
    const std::string assets = p::join(project.folder(), "assets"), manifest = p::join(project.folder(), "assets.manifest.json");
    jage::physics::MaterialValues v;
    v.friction = friction;
    if (!p::create_directories(assets) || !p::write_text(p::join(assets, "gravel.physicsmaterial.json"), jage::physics::physics_material_json(v, ""))) return false;
    jage::assets::Manifest m;
    (void)m.load(manifest);
    if (m.find(jage::assets::AssetId{kGravel}) == nullptr) {
        jage::assets::ManifestEntry entry;
        entry.id = jage::assets::AssetId{kGravel};
        entry.path = "gravel.physicsmaterial.json";
        entry.licence = "test";
        (void)m.add(std::move(entry));
        if (!m.save()) return false;
    }
    jage::physics::use_project_materials(project);
    return jage::physics::material_values(kGravel).friction == friction;
}

// Packs both targets, or the client's alone: `baked` chunks each, and every package on the disk is what a bake gives now.
bool packs(const sc::Project& project, std::uint32_t baked, bool server = true) {
    bool ok = true;
    for (const st::PackageTarget target : {st::PackageTarget::Client, st::PackageTarget::Server}) {
        if (target == st::PackageTarget::Server && !server) continue;
        st::PackResult r;
        std::string error;
        if (!st::pack_world(project, "world", target, 2, r, error)) { std::printf("  %s\n", error.c_str()); return false; }
        if (r.baked != baked || r.reused != 4 - baked) { std::printf("  %s: %u baked and %u reused, expected %u baked\n", std::string(st::target_name(target)).c_str(), r.baked, r.reused, baked); ok = false; }
        for (std::uint32_t k = 0; k < 4; ++k) {
            std::vector<std::uint8_t> there, now;
            std::vector<sc::Issue> issues;
            st::ClientStats cs;
            st::PackageStats ss;
            const bool made = target == st::PackageTarget::Client ? st::bake_client_chunk(project, cell_dir(project, k), grid64(), k % 2, k / 2, now, cs, issues)
                                                                  : st::bake_server_chunk(project, cell_dir(project, k), grid64(), k % 2, k / 2, now, ss, issues);
            if (!made || !p::read_file(st::packed_package_path(project, "world", target, grid64().key_of(k % 2, k / 2)), there) || there != now) {
                std::printf("  %s: the package of chunk %u is not what it bakes to now\n", std::string(st::target_name(target)).c_str(), k);
                ok = false;
            }
        }
    }
    return ok;
}
}  // namespace

// Bug: one digest over all prefabs was in every chunk's key and in the index state, so a changed creature that no chunk held read a whole
// world again and baked every chunk of it.
JAGE_TEST(client, a_changed_prefab_or_material_bakes_the_chunks_that_use_it_and_no_other) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-uses", false);
    { const bool held = client_world(world_dir, 4, project); JAGE_CHECK(held); if (!held) return; }
    JAGE_CHECK(write_prefab(project, "leaf", 1) && write_prefab(project, "nest", 1, "prefabs/leaf") && write_prefab(project, "creature", 1) && write_gravel(project, 0.25f));
    JAGE_CHECK(place(project, 0, "prefabs/nest") && place(project, 1, "prefabs/leaf") && place(project, 2, nullptr, kGravel));
    st::BuildOptions options;
    options.state = world_dir.child("state/uses.state");
    const auto parsed = [&] {
        st::BuildResult warm, cold;
        std::string error;
        JAGE_CHECK(st::build_world_index(project, "world", options, warm, error) && st::build_world_index(project, "world", st::BuildOptions{}, cold, error));
        JAGE_CHECK(warm.errors() == 0 && warm.bytes == cold.bytes && warm.uses == cold.uses && warm.meshes == cold.meshes && warm.enabled == cold.enabled);
        return warm.parsed;
    };
    JAGE_CHECK(parsed() == 4 && packs(project, 4));
    JAGE_CHECK(parsed() == 0 && packs(project, 0));
    // held by no chunk
    JAGE_CHECK(write_prefab(project, "creature", 2) && parsed() == 0 && packs(project, 0));
    // held by one chunk itself, by another through a nested prefab
    JAGE_CHECK(write_prefab(project, "leaf", 2) && parsed() == 2 && packs(project, 2));
    // no more held by one of them
    JAGE_CHECK(unplace(project, 1) && parsed() == 1 && packs(project, 1));
    JAGE_CHECK(write_prefab(project, "leaf", 3) && parsed() == 1 && packs(project, 1));
    // no more held by the prefab the other holds
    JAGE_CHECK(write_prefab(project, "nest", 1) && parsed() == 1 && packs(project, 1));
    JAGE_CHECK(write_prefab(project, "leaf", 4) && parsed() == 0 && packs(project, 0));
    // held again, by both ways
    JAGE_CHECK(write_prefab(project, "nest", 1, "prefabs/leaf") && place(project, 1, "prefabs/leaf") && parsed() == 2 && packs(project, 2));
    // a material's values are in the packages of its colliders, and in no index
    JAGE_CHECK(write_gravel(project, 0.75f) && parsed() == 0 && packs(project, 1));
    // a prefab the project does not have leaves its instance out, and the chunk bakes whole once it is there
    JAGE_CHECK(place(project, 3, "prefabs/late") && packs(project, 1) && packs(project, 1));
    JAGE_CHECK(write_prefab(project, "late", 1) && packs(project, 1) && packs(project, 0));
}

// Bug: a terrain report taken from the state named no layer material, so the second pack baked every terrain chunk again without them.
JAGE_TEST(client, the_terrain_layers_materials_stay_in_the_packages_of_the_second_pack) {
    const Pool pool(0);
    jage::physics::link_physics_components();
    st::link_streaming_components();
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-ground", false);
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{4, 4, 4, 4, 13};
    spec.colliders = sc::Distribution{2, 2, 2, 2, 7};
    spec.terrain = 9;
    spec.paint = 2;
    sc::WorldReport report;
    std::string error;
    std::vector<sc::Issue> issues;
    sc::Document w;
    { const bool held = sc::generate_synthetic_world(world_dir.path(), spec, report, error) && project.open(world_dir.path(), error) && w.load(scene_dir(project, "world"), issues); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    sc::WorldTerrain t = w.terrain();
    t.layer_materials = {kGravel};
    w.set_terrain(t);
    JAGE_CHECK(w.save(issues) && write_gravel(project, 0.25f));
    // stamps that are settled, so the report comes from the state
    for (std::uint32_t k = 0; k < 4; ++k)
        for (const char* sub : {"", "objects"}) {
            std::vector<p::FileInfo> list;
            const std::string dir = p::join(cell_dir(project, k), sub);
            if (p::list_directory(dir, list)) for (const p::FileInfo& f : list) if (!f.directory) JAGE_CHECK(p::set_modified_time(p::join(dir, f.name), p::wall_ns() - 3'600'000'000'000));
        }
    for (const st::PackageTarget target : {st::PackageTarget::Client, st::PackageTarget::Server}) {
        st::PackResult first, second, other;
        JAGE_CHECK(write_gravel(project, 0.25f) && st::pack_world(project, "world", target, 2, first, error) && st::pack_world(project, "world", target, 2, second, error));
        JAGE_CHECK(first.baked == 4 && second.baked == 0);
        JAGE_CHECK(write_gravel(project, 0.75f) && st::pack_world(project, "world", target, 2, other, error) && other.baked == 4);
        std::vector<std::uint8_t> bytes;
        st::ServerPackage server;
        st::ClientPackage client;
        JAGE_CHECK(p::read_file(st::packed_package_path(project, "world", target, grid64().key_of(0, 0)), bytes));
        if (target == st::PackageTarget::Client) JAGE_CHECK(st::decode_client_package(bytes, client, error) && !client.terrain.layers.empty() && client.terrain.layers[0].friction == 0.75f);
        else JAGE_CHECK(st::decode_server_package(bytes, server, error) && !server.layers.empty() && server.layers[0].friction == 0.75f);
    }
}

JAGE_TEST(client, the_streaming_thread_bakes_a_pending_chunk_while_the_pool_is_busy) {
    namespace jobs = jage::jobs;
    const Pool pool(2);
    if (jobs::worker_count() != 2) { JAGE_CHECK(false); return; }
    sc::Project project;
    const jage::test::TempDir dir("streaming-reader-bake", false);
    std::string error;
    st::PackResult pack;
    st::WorldIndex index;
    if (!client_world(dir, 4, project) || !st::pack_world(project, "world", st::PackageTarget::Client, 2, pack, error, 0, nullptr, true) ||
        pack.pending == nullptr || !st::WorldIndex::parse(pack.index_bytes, index, error)) { JAGE_CHECK(false); return; }
    struct Read {
        st::PendingBakes* pending;
        std::string path;
        std::atomic<bool> done{false};
        bool ok = false;
    } read{pack.pending.get(), st::packed_package_path(project, "world", st::PackageTarget::Client, index.name(0))};
    st::PackageReader reader;
    reader.context = &read;
    reader.read = [](void* context, std::uint32_t unit, std::vector<std::uint8_t>& out, std::string& why) {
        auto& r = *static_cast<Read*>(context);
        r.ok = unit == 0 && jobs::current_worker() == ~0u && !jobs::beside_pool() && r.pending->ensure(unit, why) &&
               !jobs::beside_pool() && p::read_file(r.path, out) && !out.empty();
        r.done = true;
        return r.ok;
    };
    e::World world;
    st::Residency residency;
    st::ResidencyProfile profile = st::ResidencyProfile::client();
    profile.reads_in_flight = 1;
    if (!residency.attach(world, index, reader, profile, error)) { JAGE_CHECK(false); return; }
    const jage::test::HangDeadline wait;
    std::atomic<bool> busy{false}, go{false};
    jobs::Counter held;
    jobs::run({.name = "held", .fn = [&] {
        busy = true;
        while (!go && wait.open()) p::sleep_ns(1'000'000);
    }, .signal = &held, .top_level = true, .background = true});
    while (!busy && wait.open()) p::sleep_ns(1'000'000);
    pack.pending->start();
    residency.keep_units(std::array<std::uint32_t, 1>{0});
    residency.update(world, 0);
    while (!read.done && wait.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(wait.open() && busy && read.done && read.ok && pack.pending->left() == 3);
    go = true;
    jobs::wait(held);
    pack.pending->wait();
}

JAGE_TEST(client, the_last_close_releases_the_pack_at_the_end_of_the_current_write) {
    const Pool pool(2);
    sc::Project project;
    const jage::test::TempDir dir("streaming-close-pack", false);
    if (!client_world(dir, 4, project)) { JAGE_CHECK(false); return; }
    p::OpenFolder first(dir.path()), last(dir.path());
    std::string error;
    st::PackResult pack;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, pack, error, 0, nullptr, true) && pack.pending != nullptr);
    if (pack.pending == nullptr) return;
    first.close();
    JAGE_CHECK(st::pack_running(project, "world"));
    struct Write {
        std::atomic<bool> began{false}, go{false};
        jage::test::HangDeadline wait{60};
    } write;
    p::detail::set_write_pause([](void* data, std::string_view path) {
        if (!path.ends_with(".jagechunk")) return;
        auto& w = *static_cast<Write*>(data);
        w.began = true;
        while (!w.go && w.wait.open()) p::sleep_ns(1'000'000);
    }, &write);
    bool baked = false;
    std::thread reader([&] {
        const jage::jobs::BesidePool own;
        baked = pack.pending->ensure(0, error);
    });
    while (!write.began && write.wait.open()) p::sleep_ns(1'000'000);
    last.close();
    JAGE_CHECK(write.began && write.wait.open() && st::pack_running(project, "world"));
#if defined(_WIN32)
    const std::string lock = p::join(dir.path(), "cache/streaming/world/pack.lock");
    JAGE_CHECK(!p::remove_file(lock) && p::exists(lock));
    const std::string moved = dir.path() + "-moved";
    const bool renamed = p::rename(dir.path(), moved);
    if (renamed) JAGE_CHECK(p::rename(moved, dir.path()));
    JAGE_CHECK(!renamed);
#endif
    write.go = true;
    reader.join();
    p::detail::set_write_pause(nullptr, nullptr);
    JAGE_CHECK(baked && pack.pending->left() == 3 && !st::pack_running(project, "world"));
    p::OpenFolder reopened(dir.path());
    JAGE_CHECK(!pack.pending->ensure(1, error) && error == "stopped");
    pack.pending->start();
    pack.pending->wait();
    JAGE_CHECK(pack.pending->left() == 3 && !p::exists(pack.index));
}

// A window's pack: the world's index is there before its chunks, which bake beside the frames, the nearest first. It ends as a pack does.
JAGE_TEST(client, a_pack_for_later_bakes_what_is_asked_for_then_the_nearest_and_ends_as_a_pack_does) {
    const Pool pool(2);  // one background job at a time
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-later", false);
    { const bool held = client_world(world_dir, 4, project); JAGE_CHECK(held); if (!held) return; }
    std::string error;
    st::PackResult whole, later, second;
    const auto files = [&] {
        std::vector<std::vector<std::uint8_t>> out(5);
        JAGE_CHECK(p::read_file(st::packed_index_path(project, "world", st::PackageTarget::Client), out[4]));
        for (std::uint32_t k = 0; k < 4; ++k) JAGE_CHECK(p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Client, grid64().key_of(k % 2, k / 2)), out[k]));
        return out;
    };
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, whole, error) && whole.baked == 4);
    const std::vector<std::vector<std::uint8_t>> before = files();
    const std::string store = std::string(p::parent_path(whole.index));
    JAGE_CHECK(p::remove_file(whole.index) && p::remove_file(p::join(store, "client.keys")));
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, later, error, 0, nullptr, true) && later.pending != nullptr; JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    st::WorldIndex index;
    JAGE_CHECK(later.baked == 4 && later.reused == 0 && later.pending->left() == 4 && !p::exists(later.index) && st::WorldIndex::parse(later.index_bytes, index, error));
    for (std::uint32_t k = 0; k < 4; ++k) { const st::PackageEntry* e = index.package(st::PackageTarget::Client, k); JAGE_CHECK(e != nullptr && e->present()); }
    JAGE_CHECK(!st::pack_world(project, "world", st::PackageTarget::Client, 2, second, error, 0) && second.busy);
    JAGE_CHECK(later.pending->ensure(1, error) && later.pending->ensure(1, error) && later.pending->left() == 3);
    // a thread outside the pool waits for these bakes, whatever it would wait for another process
    st::PackResult waited;
    std::string why;
    std::atomic<bool> begun{false};
    bool took = false;
    std::thread play([&] { begun = true; took = st::pack_world(project, "world", st::PackageTarget::Client, 2, waited, why, 0); });
    while (!begun) p::sleep_ns(1'000'000);
    p::sleep_ns(100'000'000);
    later.pending->look_from(96, 96);
    later.pending->start();
    later.pending->wait();
    play.join();
    JAGE_CHECK(took && waited.reused == 4 && waited.baked == 0);
    const std::vector<std::uint32_t> made = later.pending->made();
    JAGE_CHECK(made == (std::vector<std::uint32_t>{1, 3, 2, 0}) && later.pending->left() == 0 && later.pending->closed() && later.pending->ensure(0, error));
    JAGE_CHECK(files() == before);
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, second, error, 0, nullptr, true) && second.reused == 4 && second.pending == nullptr && packs(project, 0, false));
}

// What changes on the disk before its bake is not kept under the key of what was there; a chunk that does not bake fails alone, and a
// world that closes keeps what is made.
JAGE_TEST(client, a_pack_for_later_keeps_only_what_still_is_what_it_was_keyed_by) {
    const Pool pool(2);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-later-changed", false);
    { const bool held = client_world(world_dir, 4, project); JAGE_CHECK(held); if (!held) return; }
    std::string error;
    JAGE_CHECK(write_prefab(project, "leaf", 1) && place(project, 0, "prefabs/leaf") && place(project, 1, "prefabs/leaf"));
    const auto pack = [&](st::PackResult& r) {
        const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 2, r, error, 0, nullptr, true);
        JAGE_CHECK(held);
        return held && r.pending != nullptr;
    };
    st::PackResult r;
    { const bool held = pack(r); JAGE_CHECK(held && r.baked == 4); if (!held) return; }
    JAGE_CHECK(r.pending->ensure(0, error) && r.pending->ensure(2, error));
    JAGE_CHECK(write_prefab(project, "leaf", 2) && place(project, 3, "prefabs/leaf"));
    r.pending->start();
    r.pending->wait();
    JAGE_CHECK(packs(project, 3, false));  // both holders and the one that became a holder
    // closed after one bake
    JAGE_CHECK(p::remove_file(p::join(p::parent_path(r.index), "client.keys")));
    { const bool held = pack(r); JAGE_CHECK(held && r.baked == 4); if (!held) return; }
    JAGE_CHECK(r.pending->ensure(2, error));
    r.pending->stop();
    JAGE_CHECK(!r.pending->ensure(3, error) && error == "stopped");
    r.pending->start();
    r.pending->wait();
    { const bool held = pack(r); JAGE_CHECK(held && r.baked == 3 && r.reused == 1); if (!held) return; }
    const std::string scene = p::join(cell_dir(project, 3), "chunk.json");
    std::string text;
    JAGE_CHECK(p::read_text(scene, text) && p::write_text(scene, "{"));
    {
        PackSaid said;
        JAGE_CHECK(!r.pending->ensure(3, error) && error.find("does not bake") != std::string::npos);
        r.pending->start();
        r.pending->wait();
        JAGE_CHECK(r.pending->left() == 0 && r.pending->made().size() == 3);
    }
    JAGE_CHECK(p::write_text(scene, text) && packs(project, 1, false));
}

// The bake's rules for Enabled are in the key of a unit that holds one, itself or through a prefab, and in no other's.
JAGE_TEST(client, only_a_chunk_with_an_enabled_gets_another_key_from_the_enabled_rules) {
    sc::Project project;
    std::uint32_t k = 0;
    const jage::test::TempDir world_dir("streaming-client-enabled-key", false);
    { const bool held = client_world(world_dir, 0, project, &k); JAGE_CHECK(held); if (!held) return; }
    const std::string dir = scene_dir(project, "world/" + grid64().key_of(k % 2, k / 2));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(dir, issues));
    doc.find(doc.roots().front())->components["Enabled"] = j::Value(j::Object{{"value", j::Value(false)}});
    JAGE_CHECK(doc.save(dir, issues));
    std::string error;
    st::BuildResult built;
    st::WorldIndex index;
    { const bool held = st::build_world_index(project, "world", st::BuildOptions{}, built, error) && st::WorldIndex::parse(built.bytes, index, error); JAGE_CHECK(held); if (!held) return; }
    st::BuildResult before = built;
    before.enabled.clear();
    const jage::core::Sha256 context = st::client_bake_context(grid64(), st::client_schema_fingerprint());
    int other = 0;
    for (std::uint32_t u = 0; u < index.unit_count(); ++u)
        for (const st::PackageTarget target : {st::PackageTarget::Client, st::PackageTarget::Server}) {
            const bool same = st::unit_package_key(context, index, u, built, target) == st::unit_package_key(context, index, u, before, target);
            JAGE_CHECK(same == (built.enabled[u] == 0));
            other += same ? 0 : 1;
        }
    JAGE_CHECK(other == 2);
}

// Bug: a flow package kept its key when its version moved, so a package of the version before was reused and refused at load.
struct StreamingTestWater { jage::schema::StringId flow_field{}; };
JAGE_TEST(client, only_a_chunk_with_a_flow_field_gets_another_key_from_the_flow_version) {
    // a chunk with an unknown component is read at every build, and these tests load no water
    jage::schema::register_declared<StreamingTestWater>("Water", 1, true, [](jage::schema::Builder<StreamingTestWater>& t) { t.field("flow_field", &StreamingTestWater::flow_field); });
    sc::Project project;
    std::uint32_t k = 0;
    const jage::test::TempDir world_dir("streaming-client-flow-key", false);
    { const bool held = client_world(world_dir, 0, project, &k); JAGE_CHECK(held); if (!held) return; }
    const std::string dir = scene_dir(project, "world/" + grid64().key_of(k % 2, k / 2));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(dir, issues));
    doc.find(doc.roots().front())->components["Water"] = j::Value(j::Object{{"flow_field", j::Value("00000000000004d2")}});
    JAGE_CHECK(doc.save(dir, issues));
    std::string error;
    st::BuildResult built, again;
    st::WorldIndex index;
    st::BuildOptions options;
    options.state = world_dir.child("state/flow-key.state");
    { const bool held = st::build_world_index(project, "world", options, built, error) && st::WorldIndex::parse(built.bytes, index, error); JAGE_CHECK(held); if (!held) return; }
    // the state of the build before keeps it, too
    JAGE_CHECK(st::build_world_index(project, "world", options, again, error) && again.errors() == 0 && again.parsed == 0 && again.flows == built.flows);
    st::BuildResult before = built;
    before.flows.clear();
    const jage::core::Sha256 context = st::client_bake_context(grid64(), st::client_schema_fingerprint());
    int other = 0;
    for (std::uint32_t u = 0; u < index.unit_count(); ++u)
        for (const st::PackageTarget target : {st::PackageTarget::Client, st::PackageTarget::Server}) {
            const bool same = st::unit_package_key(context, index, u, built, target) == st::unit_package_key(context, index, u, before, target);
            JAGE_CHECK(same == (built.flows[u] == 0));
            other += same ? 0 : 1;
        }
    JAGE_CHECK(other == 2);
}

// Proxy reads take the bytes in flight into account as content reads do: under a budget of one byte one read is out at a time.
JAGE_TEST(client, proxy_reads_stay_within_the_bytes_in_flight) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-far-budget", false);
    JAGE_CHECK(client_world(world_dir, 4, project));
    for (std::uint32_t k = 0; k < 4; ++k) {
        const std::string key = grid64().key_of(k % 2, k / 2);
        JAGE_CHECK(write_proxy_folder(st::proxy_folder(project, "world", key), sc::directory_digest(scene_dir(project, "world/" + key)), static_cast<std::uint8_t>(k)));
    }
    st::PackResult packed;
    std::string error;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error));
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::read(packed.index, index, error));
    struct Files { std::vector<std::string> content, proxies; std::atomic<int> reads{0}; } files;
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) {
        files.content.push_back(st::packed_package_path(project, "world", st::PackageTarget::Client, index.name(c)));
        files.proxies.push_back(st::packed_package_path(project, "world", st::PackageTarget::Proxy, index.name(c)));
    }
    st::PackageReader reader;
    reader.context = &files;
    reader.read = [](void* c, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& err) {
        auto& f = *static_cast<Files*>(c);
        ++f.reads;
        if (!p::read_file(f.content[chunk], out)) { err = "no package"; return false; }
        return true;
    };
    reader.read_proxy = [](void* c, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& err) {
        auto& f = *static_cast<Files*>(c);
        ++f.reads;
        if (!p::read_file(f.proxies[chunk], out)) { err = "no proxy package"; return false; }
        return true;
    };
    FakeAssets assets;
    assets.bound = true;
    e::World world;
    st::Residency residency;
    FakeProxies fp;
    fp.assets = &assets;
    fp.world = &world;
    fp.residency = &residency;
    fp.bound = true;
    residency.set_chunk_assets(fp.table());
    residency.set_read_delay_ns(2'000'000);
    st::ResidencyProfile profile = st::ResidencyProfile::client();
    profile.late = st::LatePolicy::Wait;  // the tick is the clock here
    profile.reads_in_flight = 8;
    profile.read_bytes_in_flight = 1;
    profile.margin = 0;
    profile.proxy_radius = 1;
    JAGE_CHECK(residency.attach(world, index, reader, profile, error));
    const e::Entity source = world.create<sc::Transform, st::StreamingSource>();
    st::StreamingSource* s = world.get<st::StreamingSource>(source);
    s->activate_radius = 0;
    s->load_radius = 0;
    world.get<sc::Transform>(source)->position = {32, 0, 32};
    sc::TransformSystem transforms;
    (void)transforms.update(world);
    // one update: its own chunk's read, and no proxy read beside it
    residency.update(world, 0);
    p::sleep_ns(100'000'000);
    JAGE_CHECK(files.reads.load() == 1);
    const jage::test::HangDeadline wait;
    for (std::uint64_t tick = 1; residency.pending_proxies() != 0 && wait.open(); ++tick) {
        fp.tick = tick;
        residency.update(world, tick);
        residency.commit(world, tick);
        p::sleep_ns(3'000'000);
    }
    JAGE_CHECK(residency.counters().proxy_loads == 4 && residency.pending_proxies() == 0 && files.reads.load() == 5);
    // Bug: the end of a stream waited for the read in flight. `close` does not, and `closed` says when nothing is left to wait for.
    residency.set_read_delay_ns(300'000'000);
    world.get<sc::Transform>(source)->position = {96, 0, 96};
    (void)transforms.update(world);
    for (std::uint64_t tick = 1000; residency.pending_loads() == 0 && tick < 1010; ++tick) residency.update(world, tick);
    JAGE_CHECK(residency.pending_loads() != 0);
    p::sleep_ns(20'000'000);  // the I/O thread took it
    residency.close();
    JAGE_CHECK(!residency.closed() && residency.world() == nullptr);
    while (!residency.closed() && wait.open()) p::sleep_ns(3'000'000);
    JAGE_CHECK(residency.closed());
}

// The client decode holds its sections in order and apart, and a commit holds the entity bake to the header's row count.
JAGE_TEST(client, overlapping_sections_or_a_bake_of_other_rows_are_refused) {
    sc::Project project;
    std::uint32_t k = 0;
    const jage::test::TempDir world_dir("streaming-client-order", false);
    { const bool held = client_world(world_dir, 3, project, &k); JAGE_CHECK(held); if (!held) return; }
    std::vector<std::uint8_t> bytes;
    st::ClientStats stats;
    { const bool held = bake(project, k % 2, k / 2, bytes, stats); JAGE_CHECK(held); if (!held) return; }
    const std::size_t table = sizeof(st::ClientPackageHeader);
    std::vector<std::uint8_t> overlapping = bytes;
    std::uint32_t entities_at = 0;
    const std::uint32_t sixteen = 16;
    std::memcpy(&entities_at, overlapping.data() + table + 8, 4);
    std::memcpy(overlapping.data() + table + 4 * 16 + 8, &entities_at, 4);
    std::memcpy(overlapping.data() + table + 4 * 16 + 12, &sixteen, 4);
    st::ClientPackage pkg;
    std::string error;
    JAGE_CHECK(!st::decode_client_package(overlapping, pkg, error) && error.find("section 5 overlaps") != std::string::npos);
    JAGE_CHECK(st::decode_client_package(bytes, pkg, error) && pkg.header.rows > 1);
    pkg.header.rows -= 1;
    e::World world;
    std::vector<e::Entity> rows;
    JAGE_CHECK(!st::commit_client_package(world, pkg, rows, error) && error.find("its header") != std::string::npos && world.entity_count() == 0);
}

// The ring check runs again for a source replaced at the same count and for a radius changed in place.
JAGE_TEST(client, a_replaced_or_changed_source_changes_the_sources_key) {
    st::link_streaming_components();
    e::World world;
    e::QueryDesc q;
    q.all = {e::type_id<st::StreamingSource>()};
    e::Query sources(world, std::move(q));
    const e::Entity first = world.create<st::StreamingSource>();
    world.get<st::StreamingSource>(first)->activate_radius = 2;
    const std::uint64_t one = st::sources_key(sources);
    world.destroy(first);
    const e::Entity body = world.create<st::StreamingSource>();
    world.get<st::StreamingSource>(body)->activate_radius = 1;
    const std::uint64_t replaced = st::sources_key(sources);
    JAGE_CHECK(sources.entity_count() == 1 && replaced != one);
    world.get<st::StreamingSource>(body)->activate_radius = 3;
    JAGE_CHECK(st::sources_key(sources) != replaced && st::sources_key(sources) == st::sources_key(sources));
}

// A package length past 2^40 in the index is refused at parse: the read and memory budgets add the lengths in 64 bits.
JAGE_TEST(client, an_index_naming_a_package_longer_than_2_to_the_40_is_refused) {
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-huge", false);
    JAGE_CHECK(client_world(world_dir, 4, project));
    st::PackResult packed;
    std::string error;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error));
    st::WorldIndex index;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(st::WorldIndex::read(packed.index, index, error) && p::read_file(packed.index, bytes) && bytes.size() > 32);
    const st::PackageEntry* e = index.package(st::PackageTarget::Client, 0);
    JAGE_CHECK(e != nullptr && e->present());
    if (e == nullptr) return;
    const auto at = std::search(bytes.begin(), bytes.end(), std::begin(e->sha256), std::end(e->sha256));
    JAGE_CHECK(at != bytes.end());
    if (at == bytes.end()) return;
    const std::uint64_t huge = std::uint64_t{1} << 63;
    std::memcpy(&*(at + 32), &huge, 8);
    const jage::core::Sha256 footer = jage::core::sha256(std::span<const std::uint8_t>(bytes.data(), bytes.size() - 32));
    std::memcpy(bytes.data() + bytes.size() - 32, footer.bytes.data(), 32);
    st::WorldIndex out;
    JAGE_CHECK(!st::WorldIndex::parse(bytes, out, error) && error.find("at most 2^40") != std::string::npos);
}

// The package section's entry count goes through WorldIndex::parse: a table naming one more target than its bytes hold is refused.
JAGE_TEST(client, an_index_whose_package_section_names_more_targets_than_it_holds_is_refused_at_parse) {
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-targets", false);
    JAGE_CHECK(client_world(world_dir, 4, project));
    st::PackResult packed;
    std::string error;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error));
    st::WorldIndex index;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(st::WorldIndex::read(packed.index, index, error) && p::read_file(packed.index, bytes) && bytes.size() > 32);
    const std::uint32_t per_target = 8 + index.unit_count() * static_cast<std::uint32_t>(sizeof(st::PackageEntry));
    std::size_t at = bytes.size();
    for (std::size_t i = 0; i + 16 <= bytes.size() - 32 && at == bytes.size(); i += 4) {
        std::uint32_t e[4];
        std::memcpy(e, bytes.data() + i, 16);
        if (e[1] == 1 && e[3] == per_target && e[2] != 0) at = i;
    }
    JAGE_CHECK(at != bytes.size());
    if (at == bytes.size()) return;
    const std::uint32_t two = 2;
    std::memcpy(bytes.data() + at + 4, &two, 4);
    const jage::core::Sha256 footer = jage::core::sha256(std::span<const std::uint8_t>(bytes.data(), bytes.size() - 32));
    std::memcpy(bytes.data() + bytes.size() - 32, footer.bytes.data(), 32);
    st::WorldIndex out;
    JAGE_CHECK(!st::WorldIndex::parse(bytes, out, error) && error.find("one entry per unit for each of its targets") != std::string::npos);
}

// A chunk whose assets do not bind fails in the commit, not before it: broken() names it only after commit(), which is
// why ClientStreaming::frame checks it after the commit and before the simulation step.
JAGE_TEST(client, a_chunk_whose_assets_do_not_bind_is_broken_after_the_commit_of_its_due_tick) {
    const Pool pool(0);
    sc::Project project;
    const jage::test::TempDir world_dir("streaming-client-unbound", false);
    JAGE_CHECK(client_world(world_dir, 4, project));
    st::PackResult packed;
    std::string error;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error));
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::read(packed.index, index, error));
    PathReader files;
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) files.paths.push_back(st::packed_package_path(project, "world", st::PackageTarget::Client, index.name(c)));
    FakeAssets assets;
    st::ChunkAssets table = assets.table();
    table.hurry = [](void* c, std::uint32_t) { ++static_cast<FakeAssets*>(c)->hurried; };
    e::World world;
    st::Residency residency;
    residency.set_chunk_assets(table);
    st::ResidencyProfile profile = st::ResidencyProfile::client();
    profile.late = st::LatePolicy::Wait;  // the tick is the clock here
    profile.lead_ticks = 5;
    JAGE_CHECK(residency.attach(world, index, files.reader(), profile, error));
    const e::Entity source = world.create<sc::Transform, st::StreamingSource>();
    world.get<sc::Transform>(source)->position = {32, 0, 32};
    sc::TransformSystem transforms;
    (void)transforms.update(world);
    residency.update(world, 0);
    const std::int64_t t0 = p::monotonic_ns();
    while (residency.pending_assets() < 4 && p::monotonic_ns() - t0 < 10'000'000'000LL) { residency.update(world, 0); p::sleep_ns(1'000'000); }
    for (std::uint64_t tick = 1; tick < 5; ++tick) { residency.update(world, tick); residency.commit(world, tick); }
    residency.update(world, 5);
    JAGE_CHECK(residency.broken() == st::kNoChunk);
    residency.commit(world, 5);
    const std::uint32_t broken = residency.broken();
    JAGE_CHECK(assets.hurried >= 1 && broken != st::kNoChunk && residency.failure(broken) == "its assets did not bind");
}

// AffineTransform placement, sheared BoxCollider baking, client LocalToWorld preservation, and sheared curved collider refusal.
JAGE_TEST(client, affine_placement_and_mirrored_batch_split) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    const jage::schema::Type* collider = jage::schema::find_type("Collider");
    const jage::schema::Type* transform = jage::schema::find_type("Transform");
    JAGE_CHECK(collider != nullptr && transform != nullptr);
    if (collider == nullptr || transform == nullptr) return;
    const jage::test::TempDir tmp("streaming-affine-batch", false);
    const std::string dir = tmp.path();
    sc::WorldGrid g = grid64();
    st::ChunkSlot slot;
    slot.grid = &g;
    slot.x = 0; slot.z = 0; slot.chunk = 0;
    auto build_doc = [&](sc::Document& d, bool with_sheared_sphere) {
        d.set_name("world/c_0_0");
        sc::Entity& a = d.create("Unmirrored", {}, {}, 0x1001ull);
        j::Value ta = jage::schema::to_json(*transform, transform->defaults);
        ta.set("position", j::Value(j::Array{j::Value(10.0), j::Value(0.0), j::Value(10.0)}));
        a.components["Transform"] = std::move(ta);
        a.components["StreamingTestClientOnly"] = j::Value(j::Object{{"glow", j::Value(1.0)}});
        a.components["Collider"] = jage::schema::to_json(*collider, collider->defaults);
        sc::Entity& b = d.create("MirroredSheared", {}, {}, 0x1002ull);
        j::Array m{j::Value(-1.0), j::Value(0.0), j::Value(0.0),
                   j::Value(0.35), j::Value(1.0), j::Value(0.0),
                   j::Value(0.0), j::Value(0.0), j::Value(1.0),
                   j::Value(20.0), j::Value(0.0), j::Value(10.0)};
        b.components["AffineTransform"] = j::Value(j::Object{{"matrix", j::Value(std::move(m))}});
        b.components["StreamingTestClientOnly"] = j::Value(j::Object{{"glow", j::Value(2.0)}});
        b.components["Collider"] = jage::schema::to_json(*collider, collider->defaults);
        sc::Entity& parent = d.create("AffineParent", {}, {}, 0x1003ull);
        j::Array pm{j::Value(1.0), j::Value(0.0), j::Value(0.0),
                    j::Value(0.25), j::Value(1.0), j::Value(0.0),
                    j::Value(0.0), j::Value(0.0), j::Value(1.0),
                    j::Value(40.0), j::Value(0.0), j::Value(10.0)};
        parent.components["AffineTransform"] = j::Value(j::Object{{"matrix", j::Value(std::move(pm))}});
        sc::Entity& child = d.create("ParentedCollider", parent.id, {}, 0x1004ull);
        child.components["Transform"] = jage::schema::to_json(*transform, transform->defaults);
        child.components["Collider"] = jage::schema::to_json(*collider, collider->defaults);
        if (with_sheared_sphere) {
            sc::Entity& c = d.create("ShearedSphere", {}, {}, 0x1005ull);
            j::Array sm{j::Value(1.0), j::Value(0.0), j::Value(0.0),
                        j::Value(0.3), j::Value(1.0), j::Value(0.0),
                        j::Value(0.0), j::Value(0.0), j::Value(1.0),
                        j::Value(30.0), j::Value(0.0), j::Value(10.0)};
            c.components["AffineTransform"] = j::Value(j::Object{{"matrix", j::Value(std::move(sm))}});
            j::Value sc = jage::schema::to_json(*collider, collider->defaults);
            sc.set("shape", j::Value("Sphere"));
            c.components["Collider"] = std::move(sc);
        }
    };
    std::vector<std::uint8_t> client_bytes, server_bytes, client_statics_bytes;
    st::ClientStats cstats;
    st::PackageStats sstats, csstats;
    std::vector<sc::Issue> issues;
    sc::Document for_server, for_client, for_statics;
    build_doc(for_server, false);
    build_doc(for_client, false);
    build_doc(for_statics, false);
    JAGE_CHECK(st::bake_server_package(for_server, dir, slot, server_bytes, sstats, issues) && issues.empty());
    JAGE_CHECK(st::bake_client_statics(for_statics, dir, slot, client_statics_bytes, csstats, issues) && issues.empty());
    // the client's statics are the server's bytes without the fingerprint of the code that baked them
    st::PackageHeader head;
    std::memcpy(&head, server_bytes.data(), sizeof head);
    head.schema = 0;
    std::memcpy(server_bytes.data(), &head, sizeof head);
    JAGE_CHECK(client_statics_bytes == server_bytes && csstats.statics == 3);
    JAGE_CHECK(st::bake_client_package(for_client, dir, slot, client_bytes, cstats, issues, client_statics_bytes) && issues.empty());
    st::ClientPackage pkg;
    std::string error;
    JAGE_CHECK(st::decode_client_package(client_bytes, pkg, error));
    JAGE_CHECK(pkg.statics.size() == server_bytes.size() && std::equal(pkg.statics.begin(), pkg.statics.end(), server_bytes.begin()));
    e::World world;
    std::vector<e::Entity> rows;
    JAGE_CHECK(st::commit_client_package(world, pkg, rows, error) && rows.size() == 2);
    bool saw_sheared = false;
    for (const e::Entity r : rows) {
        if (const sc::LocalToWorld* ltw = world.get_read<sc::LocalToWorld>(r)) {
            if (ltw->value.m[0] < -0.5f && std::abs(ltw->value.m[4] - 0.35f) < 1e-4f) saw_sheared = true;
        }
    }
    JAGE_CHECK(saw_sheared);
    // sheared curved collider (Sphere) is named by the validation and left out by the chunk bake
    sc::Document bad;
    build_doc(bad, true);
    issues.clear();
    bad.validate(issues);
    bool val_has_shear = false;
    for (const sc::Issue& i : issues) {
        if (i.message.find("sheared Sphere, Capsule or Cylinder") != std::string::npos) val_has_shear = true;
    }
    JAGE_CHECK(val_has_shear);
    std::vector<std::uint8_t> bad_bytes;
    issues.clear();
    const bool baked_bad = st::bake_server_package(bad, dir, slot, bad_bytes, sstats, issues);
    JAGE_CHECK(baked_bad && sstats.left_out.size() == 1 && sstats.left_out.front().part == "Collider" && sstats.left_out.front().reason.find("shear") != std::string::npos);
}

// Bug: a repainted neighbour kept this chunk's server package and its old ring of paint; the layer table of a tile with 101 samples and
// holes lay 4 bytes off its 64-bit ids.
JAGE_TEST(client, a_repainted_neighbour_gives_the_server_package_its_new_ring) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    const jage::test::TempDir world_dir("streaming-server-ring", false);
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 100;
    spec.entities = sc::Distribution{1, 1, 1, 1, 4};
    spec.colliders = spec.entities;
    spec.terrain = 101;
    spec.paint = 4;
    spec.holes = 1;
    sc::WorldReport report;
    sc::Project project;
    std::string error;
    { const bool held = sc::generate_synthetic_world(world_dir.path(), spec, report, error) && project.open(world_dir.path(), error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    sc::Document w;
    std::vector<sc::Issue> issues;
    { const bool held = w.load(scene_dir(project, "world"), issues) && !report.holes.empty() && w.terrain().layers.size() > 1; JAGE_CHECK(held); if (!held) return; }
    sc::WorldTerrain t = w.terrain();
    for (std::size_t i = 0; i < t.layers.size(); ++i) {
        t.layer_materials.resize(t.layers.size(), 0);
        t.layer_materials[i] = 0x5e1ea5e000318200ull + i;
        jage::physics::bind_material(t.layer_materials[i], jage::physics::MaterialValues{});
    }
    w.set_terrain(t);
    JAGE_CHECK(w.save(issues));
    const std::uint32_t x = report.holes.front() % 2, z = report.holes.front() / 2;
    std::vector<std::uint8_t> bytes;
    st::ServerPackage pkg;
    const auto packed = [&](std::vector<std::uint8_t>& ring) {
        st::PackResult r;
        if (!st::pack_world(project, "world", st::PackageTarget::Server, 0, r, error) || !p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Server, w.grid().key_of(x, z)), bytes) ||
            !st::decode_server_package(bytes, pkg, error)) { std::printf("  %s\n", error.c_str()); return false; }
        ring.assign(pkg.paint.begin(), pkg.paint.end());
        return true;
    };
    std::vector<std::uint8_t> before, after, want;
    { const bool held = packed(before); JAGE_CHECK(held); if (!held) return; }
    JAGE_CHECK(pkg.terrain_head.hole_bytes == 1250 && pkg.layers.size() == t.layers.size() && reinterpret_cast<std::uintptr_t>(pkg.layers.data()) % alignof(jage::physics::TerrainLayerMaterial) == 0);
    // the whole neighbour in x painted with one other layer
    const std::string chunks = p::join(scene_dir(project, "world"), "chunks"), tile = p::join(chunks, w.grid().key_of(1 - x, z));
    std::vector<std::uint8_t> paint;
    std::span<const std::uint8_t> old;
    { const bool held = p::read_file(p::join(tile, std::string(sc::kPaintFile)), paint) && sc::check_paint(paint, 100, 0, old, error); JAGE_CHECK(held); if (!held) return; }
    const std::vector<std::uint8_t> fresh(old.size(), static_cast<std::uint8_t>(old.front() == 0 ? 1 : 0));
    JAGE_CHECK(p::write_file(p::join(tile, std::string(sc::kPaintFile)), sc::paint_bytes(100, fresh)));
    { const bool held = packed(after) && jage::terrain::apron_paint(chunks, w.grid(), x, z, 101, want, error); JAGE_CHECK(held); if (!held) return; }
    JAGE_CHECK(before != after && after == want);
}

// Version 5 (manual 41): section 6 carries the world layers' materials and the field paint as the server package's, and the block the
// client builds from it resolves each quad's material as the server's does.
JAGE_TEST(client, the_terrain_section_carries_the_layer_materials_and_paint_the_server_package_carries) {
    sc::Project project;
    sc::WorldReport report;
    const jage::test::TempDir world_dir("streaming-client-materials", false);
    { const bool held = terrain_world(world_dir, project, report); JAGE_CHECK(held); if (!held) return; }
    std::string error;
    sc::Document w;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.load(scene_dir(project, "world"), issues));
    sc::WorldTerrain t = w.terrain();
    t.layer_materials.assign(t.layers.size(), 0);
    for (std::size_t i = 0; i < t.layers.size(); ++i) {
        t.layer_materials[i] = 0x5e1ea5e000318100ull + i;
        jage::physics::MaterialValues v;
        v.friction = 0.1f * static_cast<float>(i + 1);
        jage::physics::bind_material(t.layer_materials[i], v);
    }
    w.set_terrain(t);
    JAGE_CHECK(w.save(issues));
    st::PackResult client, server;
    { const bool held = st::pack_world(project, "world", st::PackageTarget::Client, 0, client, error) && st::pack_world(project, "world", st::PackageTarget::Server, 0, server, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    const std::string key = w.grid().key_of(1, 1);
    std::vector<std::uint8_t> cbytes, sbytes;
    st::ClientPackage cpkg;
    st::ServerPackage spkg;
    JAGE_CHECK(p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Client, key), cbytes) && p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Server, key), sbytes));
    JAGE_CHECK(st::decode_client_package(cbytes, cpkg, error) && st::decode_server_package(sbytes, spkg, error));
    const std::uint32_t s = cpkg.terrain.head->samples;
    JAGE_CHECK(cpkg.header.version == st::kClientPackageVersion && spkg.header.version == st::kPackageVersion);
    JAGE_CHECK(cpkg.terrain.layers.size() == t.layers.size() && cpkg.terrain.paint.size() == static_cast<std::size_t>(s + 3) * (s + 3));
    JAGE_CHECK(spkg.layers.size() == cpkg.terrain.layers.size() && std::equal(spkg.paint.begin(), spkg.paint.end(), cpkg.terrain.paint.begin(), cpkg.terrain.paint.end()));
    for (std::size_t i = 0; i < t.layers.size(); ++i) JAGE_CHECK(cpkg.terrain.layers[i].material == t.layer_materials[i] && cpkg.terrain.layers[i].friction == 0.1f * static_cast<float>(i + 1) && spkg.layers[i].material == t.layer_materials[i]);
    // the field paint is the surface map's, the quads beyond its ring the ring's nearest
    std::vector<std::uint8_t> field;
    jage::terrain::field_paint(cpkg.terrain.quads, s, field);
    JAGE_CHECK(field.size() == cpkg.terrain.paint.size() && std::equal(field.begin(), field.end(), cpkg.terrain.paint.begin()));
    // both blocks answer each quad centre of the tile with the paint's material
    st::ServerPackage statics;
    std::vector<std::uint8_t> statics_bytes(cpkg.statics.begin(), cpkg.statics.end());
    if (!statics_bytes.empty()) JAGE_CHECK(st::decode_server_package(statics_bytes, statics, error));
    jage::physics::PreparedBlock cblock, sblock;
    bool restored = false;
    JAGE_CHECK(st::prepare_client_block(cpkg, statics, 4, cblock, restored, error) && st::prepare_package_block(spkg, 4, sblock, restored, error));
    e::World cw, sw;
    JAGE_CHECK(jage::physics::reserve_static_blocks(cw, 9, 4, error) && jage::physics::commit_static_blocks(cw, std::span<jage::physics::PreparedBlock>(&cblock, 1), error));
    JAGE_CHECK(jage::physics::reserve_static_blocks(sw, 9, 4, error) && jage::physics::commit_static_blocks(sw, std::span<jage::physics::PreparedBlock>(&sblock, 1), error));
    const sc::HeightsHead& h = cpkg.terrain.head->heights;
    std::uint32_t agree = 0, checked = 0;
    for (std::uint32_t q = 0; q + 1 < s; q += 7) {
        const double x = h.corner[0] + (q + 0.5) * static_cast<double>(h.spacing), z = h.corner[2] + (q + 0.5) * static_cast<double>(h.spacing);
        const std::uint8_t quad = cpkg.terrain.quads[static_cast<std::size_t>(q + 1) * (s + 1) + q + 1];
        if (quad == jage::terrain::kCutQuad) continue;
        const jage::physics::TerrainMaterials a = jage::physics::terrain_materials(cw, x, z), b = jage::physics::terrain_materials(sw, x, z);
        ++checked;
        agree += a.count >= 1 && b.count == a.count && a.material[0] == b.material[0] && a.material[0] == t.layer_materials[quad] ? 1u : 0u;
    }
    JAGE_CHECK(checked > 0 && agree == checked);
    jage::physics::release(cw);
    jage::physics::release(sw);
}

JAGE_TEST(client, group_members_are_known_before_the_chunk_is_committed) {
    st::link_streaming_components();
    sc::Document doc;
    auto& tree = doc.create("Tree", {});
    tree.components["Transform"] = j::Object{{"position", j::Array{2, 0, 3}}, {"scale", j::Array{2, 2, 2}}};
    tree.components["LodGroup"] = j::Object{{"size", 3}, {"reference_point", j::Array{0, 1, 0}},
        {"levels", j::Array{j::Object{{"screen_height", 0.3}}, j::Object{{"screen_height", 0.02}}}}};
    const auto root = tree.id;
    for (int level = 0; level < 2; ++level) {
        auto& e = doc.create("Crown", root);
        e.components["Transform"] = j::Object{};
        e.components["MeshRenderer"] = j::Object{{"mesh", level ? "aa001100aa001102" : "aa001100aa001101"}};
        e.components["LodMember"] = j::Object{{"group", root.str()}, {"level", level}};
    }
    std::vector<std::uint8_t> bytes;
    st::ClientStats stats;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(st::bake_client_package(doc, "trees", st::ChunkSlot::cell(grid64(), 0, 0), bytes, stats, issues));
    st::ClientPackage pkg;
    std::string error;
    JAGE_CHECK(st::decode_client_package(bytes, pkg, error));
    JAGE_CHECK(pkg.header.version == 10 && pkg.header.sections == 11);
    if (pkg.header.sections != 11) return;
    std::uint32_t section[4]{};
    std::memcpy(section, bytes.data() + 64 + 10 * 16, sizeof section);
    JAGE_CHECK(section[0] == 11 && section[1] == 2 && section[3] == 96);
    if (section[3] != 96 || section[2] + 96 > bytes.size()) return;
    float box[4]{};
    std::memcpy(box, bytes.data() + section[2] + 32, sizeof box);
    JAGE_CHECK(box[0] == 2 && box[1] == 2 && box[2] == 3 && box[3] == 6);
    bytes[section[2] + 20] = 2;
    JAGE_CHECK(!st::decode_client_package(bytes, pkg, error));
}
