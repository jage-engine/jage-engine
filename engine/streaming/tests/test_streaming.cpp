#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/cell_reader.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/test/test.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace sc = jage::scene;
namespace st = jage::streaming;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

jage::test::TempDir fresh(const char* tag) { return jage::test::TempDir(std::string("streaming-") + tag, false); }

sc::WorldSpec small_spec() {
    jage::physics::link_physics_components();
    sc::WorldSpec s;
    s.count_x = s.count_z = 4;
    s.cell = 64;
    s.entities = sc::Distribution{3, 20, 40, 40, 160};
    s.colliders = sc::Distribution{1, 5, 10, 10, 40};
    s.far_reaching = 1;
    s.outliers = 1;
    return s;
}

bool generate(const std::string& folder, const sc::WorldSpec& spec, sc::WorldReport& report) {
    std::string error;
    const bool ok = sc::generate_synthetic_world(folder, spec, report, error);
    if (!ok) std::printf("generate: %s\n", error.c_str());
    return ok;
}

bool build(const std::string& folder, st::BuildResult& r, unsigned workers = 2, const std::string& state = {}) {
    sc::Project project;
    std::string error;
    st::BuildOptions o;
    o.workers = workers;
    o.state = state;
    const bool ok = project.open(folder, error) && st::build_world_index(project, "world", o, r, error);
    if (!ok) std::printf("build: %s\n", error.c_str());
    return ok;
}

// a world document with no chunk directories: every cell absent, the grid's full index
bool empty_world(const std::string& folder, double ox, double oz, double cell, std::uint32_t nx, std::uint32_t nz) {
    std::string error;
    if (!sc::Project::create(folder, "grid", error)) return false;
    sc::Project project;
    if (!project.open(folder, error)) return false;
    (void)project.add_document("world", "world");
    sc::Document w;
    w.set_kind(sc::DocumentKind::World);
    w.set_name("world");
    sc::WorldGrid g;
    g.origin_x = ox;
    g.origin_z = oz;
    g.cell = cell;
    g.count_x = nx;
    g.count_z = nz;
    w.set_grid(g);
    std::vector<sc::Issue> issues;
    return w.save(scene_dir(project, "world"), issues) && project.save(error);
}

std::string chunk_dir(const std::string& folder, const char* key) { return p::join(folder, std::string("scenes/world/chunks/") + key); }

j::Value follow(std::uint64_t stable) { return j::Value(j::Object{{"target", j::Value(sc::stable_ref_text(stable))}}); }

std::size_t count_issues(const st::BuildResult& r, const char* needle, bool error) {
    return static_cast<std::size_t>(std::count_if(r.issues.begin(), r.issues.end(), [&](const st::BuildIssue& i) { return i.error == error && i.text().find(needle) != std::string::npos; }));
}

double next_unit(std::uint64_t& state) {
    const std::uint64_t v = jage::core::xxh64(&state, sizeof state, 0x5eed);
    ++state;
    return static_cast<double>(v >> 11) * (1.0 / 9007199254740992.0);
}

std::int32_t brute(double v, double origin, double cell, std::int32_t n) {
    for (std::int32_t i = 0; i < n; ++i) if (v >= origin + static_cast<double>(i) * cell && v < origin + static_cast<double>(i + 1) * cell) return i;
    return -1;
}

}  // namespace

// Streaming files lie below cache/streaming/<world>, cache/ made when missing; a world name must be one folder name.
JAGE_TEST(index, streaming_cache_paths_take_one_folder_name_and_lie_below_the_cache_root) {
    const jage::test::TempDir dir("streaming-cache-paths", false);
    const std::string root = p::join(dir.path(), "game");
    std::string error, path;
    JAGE_CHECK(sc::Project::create(root, "demo", error) && p::remove_directory(p::join(root, "cache")));
    sc::Project project;
    JAGE_CHECK(project.open(root, error));
    JAGE_CHECK(st::default_index_path(project, "w", path, error) && path == p::join(p::resolved_path(root), "cache/streaming/w/world.jageworld") && p::is_directory(p::join(root, "cache")));
    for (const std::string_view bad : {"../x", "a/b", "", ".."}) JAGE_CHECK(!st::default_index_path(project, bad, path, error) && path.empty() && st::default_index_path(project, bad).empty());
    JAGE_CHECK(st::packed_package_path(project, "w", st::PackageTarget::Client, "000_000", path, error) && path == p::join(p::resolved_path(root), "cache/streaming/w/client/000_000.jagechunk"));
}

// A chunk folder that is a link out of the project is not indexed and nothing below it is read.
JAGE_TEST(index, a_chunk_folder_that_links_out_of_the_project_is_not_indexed) {
    const jage::test::TempDir dir("streaming-chunk-link-out", false), away_dir("streaming-chunk-link-out-away", false);
    const std::string& folder = dir.path();
    sc::WorldReport report;
    JAGE_CHECK(generate(folder, small_spec(), report));
    const std::string chunk = chunk_dir(folder, "001_001"), away = p::join(away_dir.path(), "chunk");
    JAGE_CHECK(p::create_directories(away_dir.path()) && p::rename(chunk, away) && p::create_directory_link(away, chunk));
    st::BuildResult r;
    JAGE_CHECK(build(folder, r));
    JAGE_CHECK(count_issues(r, "not indexed", true) == 1 && count_issues(r, "outside its root", true) == 1);
    (void)p::remove_link(chunk);
    (void)p::remove_directory(folder);
}

// A chunk folder that links to another place inside the project is indexed as the folder was, to the byte.
JAGE_TEST(index, a_chunk_folder_that_links_inside_the_project_is_indexed) {
    const jage::test::TempDir dir("streaming-chunk-link-inside", false);
    const std::string& folder = dir.path();
    sc::WorldReport report;
    JAGE_CHECK(generate(folder, small_spec(), report));
    st::BuildResult before, after;
    JAGE_CHECK(build(folder, before));
    const std::string chunk = chunk_dir(folder, "001_001"), moved = p::join(folder, "shared/001_001");
    JAGE_CHECK(p::create_directories(p::join(folder, "shared")) && p::rename(chunk, moved) && p::create_directory_link(moved, chunk));
    JAGE_CHECK(build(folder, after) && after.errors() == before.errors() && count_issues(after, "not indexed", true) == 0);
    JAGE_CHECK(after.parsed == before.parsed && after.entities == before.entities && after.bytes == before.bytes);
    (void)p::remove_link(chunk);
    (void)p::remove_directory(folder);
}

// Bug: chunks a broken-off listing did not name were missing from the index without a word.
JAGE_TEST(index, a_world_whose_chunk_folder_cannot_be_read_to_its_end_is_not_indexed) {
    const jage::test::TempDir dir("streaming-chunks-listing", false);
    const std::string& folder = dir.path();
    sc::WorldReport report;
    sc::Project project;
    std::string error;
    JAGE_CHECK(generate(folder, small_spec(), report) && project.open(folder, error));
    st::BuildResult r;
    p::detail::set_listing_fault([](std::string_view at) { return at.ends_with("/scenes/world/chunks"); });
    const bool indexed = st::build_world_index(project, "world", {}, r, error);
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(!indexed && error.find("scenes/world/chunks to its end") != std::string::npos);
}

JAGE_TEST(format, an_empty_cell_read_needs_neither_buffer_and_keeps_the_cursor) {
    st::detail::CellReader r{std::span<const std::uint8_t>{}};
    JAGE_CHECK(r.take(nullptr, 0) && r.ok && r.at == 0);
    (void)r.u8();
    JAGE_CHECK(!r.take(nullptr, 0) && !r.ok && r.at == 0);
}

// a world and a chunk save byte-identically and load back with their grid, layers, layer, bounds and flag
JAGE_TEST(format, world_and_chunk_documents_round_trip_byte_identically) {
    const jage::test::TempDir dir_dir = fresh("format");
    const std::string& dir = dir_dir.path();
    sc::Document w;
    w.set_kind(sc::DocumentKind::World);
    w.set_name("earth");
    sc::WorldGrid g;
    g.origin_x = -8192;
    g.origin_z = -8192;
    g.count_x = 32;
    g.count_z = 32;
    w.set_grid(g);
    w.set_layers({"base", "vegetation"});
    (void)w.create("sun", {});
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.save(dir, issues));
    sc::Document chunk;
    chunk.set_kind(sc::DocumentKind::Chunk);
    chunk.set_name("earth/015_009");
    chunk.set_layer("vegetation");
    sc::ChunkBounds b;
    b.set = true;
    b.max[0] = b.max[1] = b.max[2] = 512;
    chunk.set_bounds(b);
    chunk.set_always_loaded(true);
    (void)chunk.create("rock", {});
    const std::string cdir = p::join(dir, "chunks/015_009");
    JAGE_CHECK(chunk.save(cdir, issues));
    JAGE_CHECK(p::exists(p::join(cdir, "chunk.json")) && !p::exists(p::join(cdir, "scene.json")));
    sc::Document w2, c2;
    JAGE_CHECK(w2.load(dir, issues) && c2.load(cdir, issues) && issues.empty());
    JAGE_CHECK(w2.kind() == sc::DocumentKind::World && w2.grid() == g && w2.layers().size() == 2 && w2.entity_count() == 1);
    JAGE_CHECK(c2.kind() == sc::DocumentKind::Chunk && c2.layer() == "vegetation" && c2.bounds() == b && c2.always_loaded() && c2.entity_count() == 1);
    std::string before, after;
    JAGE_CHECK(p::read_text(p::join(cdir, "chunk.json"), before));
    JAGE_CHECK(c2.save(cdir, issues) && w2.save(dir, issues) && p::read_text(p::join(cdir, "chunk.json"), after) && before == after);
    JAGE_CHECK(w.content_hash() == w2.content_hash() && chunk.content_hash() == c2.content_hash());
    // the grid's key is canonical: 7 is 007, 32 is outside a 32-cell axis
    std::uint32_t x = 0, z = 0;
    JAGE_CHECK(g.key_of(7, 31) == "007_031" && g.parse_key("007_031", x, z) && x == 7 && z == 31);
    JAGE_CHECK(!g.parse_key("7_031", x, z) && !g.parse_key("032_000", x, z) && !g.parse_key("007_031x", x, z));
    (void)p::remove_directory(dir);
}

// a malformed grid is one issue naming the field, and the world still opens
JAGE_TEST(format, a_malformed_grid_is_one_issue_and_the_world_opens) {
    const jage::test::TempDir dir_dir = fresh("grid");
    const std::string& dir = dir_dir.path();
    JAGE_CHECK(p::create_directories(dir));
    JAGE_CHECK(p::write_text(p::join(dir, "scene.json"), R"({"format": "jage-scene", "version": 1, "name": "w", "kind": "world", "grid": {"origin": [0, 0], "cell": -1, "count": [4, 4]}, "objects": []})"));
    sc::Document d;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.load(dir, issues));
    JAGE_CHECK(issues.size() == 1 && issues[0].field == "grid" && d.grid().count_x == 1);
    (void)p::remove_directory(dir);
}

// a reference by stable id keeps its text through load and save, resolves at instantiation into another loaded scene, and one below 2^30 is refused
JAGE_TEST(format, a_reference_by_stable_id_reaches_the_always_loaded_set_when_a_chunk_is_instantiated) {
    const jage::test::TempDir folder_dir = fresh("refs");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    JAGE_CHECK(generate(folder, small_spec(), report));
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    sc::Document always, chunk;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(always.load(scene_dir(project, "world"), issues) && chunk.load(scene_dir(project, "world/002_001"), issues) && issues.empty());
    const std::uint64_t anchor = always.find(always.roots().front())->stable;
    sc::Entity& e = chunk.create("camera", {});
    e.components["FollowCamera"] = follow(anchor);
    JAGE_CHECK(chunk.save(chunk.directory(), issues));
    sc::Document again;
    JAGE_CHECK(again.load(chunk.directory(), issues) && issues.empty());
    JAGE_CHECK(again.find_name("camera")->components.at("FollowCamera").find("target")->as_string() == sc::stable_ref_text(anchor));
    jage::ecs::World world;
    sc::SceneManager flow(world, project);
    const sc::SceneHandle hw = flow.load("world", sc::LoadMode::Additive, issues);
    const sc::SceneHandle hc = flow.load("world/002_001", sc::LoadMode::Additive, issues);
    JAGE_CHECK(hw.valid() && hc.valid() && issues.empty());
    JAGE_CHECK(world.entity_count() == 1 + report.entities[1 * 4 + 2] + 1);
    const jage::ecs::Entity root = jage::ecs::find_stable(world, anchor);
    const jage::ecs::Entity cam = jage::ecs::find_stable(world, again.find_name("camera")->stable);
    JAGE_CHECK(root.valid() && cam.valid() && world.get<jage::physics::FollowCamera>(cam)->target.id == root.id());
    JAGE_CHECK(!project.loadable("world/../x") && !project.loadable("nothing/000_000") && project.loadable("world/000_000"));
    sc::Entity& low = chunk.create("low", {});
    low.components["FollowCamera"] = j::Value(j::Object{{"target", j::Value("0000000000000001")}});
    std::vector<sc::Issue> refused;
    chunk.validate(refused);
    JAGE_CHECK(refused.size() == 1 && refused[0].component == "FollowCamera");
    (void)p::remove_directory(folder);
}

// the counts hit the nearest-rank quantiles and the total exactly; impossible requests are refused with a reason
JAGE_TEST(generate, the_counts_hit_the_quantiles_and_the_total_exactly) {
    // Server entities per cell p50 8, p90 895, p99 2113, max 3513, 290 596 over 1024 cells; colliders 160.5 a cell
    std::vector<std::uint32_t> e, c;
    std::string error;
    JAGE_CHECK(sc::distribution_counts(sc::Distribution{8, 895, 2113, 3513, 290'596}, 1024, e, error));
    JAGE_CHECK(sc::distribution_counts(sc::Distribution{4, 504, 1091, 1977, 164'352}, 1024, c, error));
    std::uint64_t se = 0, sum_c = 0;
    for (std::size_t i = 0; i < 1024; ++i) { se += e[i]; sum_c += c[i]; JAGE_CHECK(c[i] <= e[i]); }
    JAGE_CHECK(se == 290'596 && sum_c == 164'352 && std::is_sorted(e.begin(), e.end()) && e.front() == 1);
    JAGE_CHECK(e[sc::nearest_rank(50, 1024)] == 8 && e[sc::nearest_rank(90, 1024)] == 895 && e[sc::nearest_rank(99, 1024)] == 2113 && e.back() == 3513);
    JAGE_CHECK(c[sc::nearest_rank(50, 1024)] == 4 && c[sc::nearest_rank(90, 1024)] == 504 && c[sc::nearest_rank(99, 1024)] == 1091 && c.back() == 1977);
    JAGE_CHECK(!sc::distribution_counts(sc::Distribution{8, 4, 2113, 3513, 290'596}, 1024, e, error));
    JAGE_CHECK(!sc::distribution_counts(sc::Distribution{8, 895, 2113, 3513, 1000}, 1024, e, error) && error.find("too small") != std::string::npos);
    JAGE_CHECK(!sc::distribution_counts(sc::Distribution{8, 895, 2113, 3513, 3'000'000}, 1024, e, error) && error.find("too large") != std::string::npos);
}

// the world is a pure function of the spec: two folders hash the same, chunk by chunk as the report says
JAGE_TEST(generate, a_world_is_a_pure_function_of_its_spec) {
    const jage::test::TempDir a_dir = fresh("gen-a"), b_dir = fresh("gen-b");
    const std::string& a = a_dir.path();
    const std::string& b = b_dir.path();
    sc::WorldReport ra, rb;
    JAGE_CHECK(generate(a, small_spec(), ra) && generate(b, small_spec(), rb));
    JAGE_CHECK(sc::directory_digest(p::join(a, "scenes")) == sc::directory_digest(p::join(b, "scenes")));
    JAGE_CHECK(ra.far_reaching.size() == 1 && ra.outliers.size() == 1 && ra.far_reaching != ra.outliers);
    std::uint64_t total = 0;
    for (std::uint32_t k = 0; k < 16; ++k) {
        sc::Document d;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(d.load(chunk_dir(a, sc::WorldGrid{}.key_of(k % 4, k / 4).c_str()), issues) && issues.empty());
        JAGE_CHECK(d.entity_count() == ra.entities[k]);
        total += d.entity_count();
    }
    JAGE_CHECK(total == 160);
    (void)p::remove_directory(a);
    (void)p::remove_directory(b);
}

// header, sections, records, names and neighbours read back; a changed byte, a newer version and a cut file are refused
JAGE_TEST(index, the_index_reads_back_and_refuses_damage) {
    const jage::test::TempDir folder_dir = fresh("index");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    st::BuildResult r;
    JAGE_CHECK(generate(folder, small_spec(), report) && build(folder, r));
    st::WorldIndex w;
    std::string error;
    JAGE_CHECK(st::WorldIndex::parse(r.bytes, w, error));
    JAGE_CHECK(w.version() == st::kIndexVersionFlippedMaterials && w.kind() == st::IndexKind::Grid && w.chunk_count() == 16 && w.portal_count() == 24 && w.has_materials());
    JAGE_CHECK(w.key_pattern() == "{x:03}_{z:03}" && w.layer_names().size() == 1 && w.layer_names()[0] == "base");
    for (std::uint32_t k = 0; k < 16; ++k) {
        const st::ChunkRecord& rec = w.record(k);
        JAGE_CHECK(rec.x == k % 4 && rec.z == k / 4 && rec.entities == report.entities[k] && rec.shapes == report.colliders[k] && rec.layers == 1);
        JAGE_CHECK(w.find(w.name(k)) == k && w.name(k) == sc::WorldGrid{}.key_of(k % 4, k / 4));
        JAGE_CHECK(w.neighbours(k).size() == static_cast<std::size_t>((k % 4 != 0) + (k % 4 != 3) + (k / 4 != 0) + (k / 4 != 3)));
    }
    const st::Neighbour n = w.neighbours(5)[0];
    JAGE_CHECK(n.chunk == 1 && n.side == 2 && n.kind == static_cast<std::uint16_t>(st::PortalKind::TerrainEdge));
    JAGE_CHECK(w.find("004_000") == st::kNoChunk);
    // no path, no time: the folder's name is nowhere in the bytes
    const std::string name(p::file_name(folder));
    JAGE_CHECK(std::search(r.bytes.begin(), r.bytes.end(), name.begin(), name.end()) == r.bytes.end());
    std::vector<std::uint8_t> bad = r.bytes;
    bad[200] ^= 1;
    st::WorldIndex x;
    JAGE_CHECK(!st::WorldIndex::parse(bad, x, error) && error.find("footer") != std::string::npos);
    bad = r.bytes;
    bad[8] = static_cast<std::uint8_t>(st::kIndexVersion + 1);
    const jage::core::Sha256 h = jage::core::sha256(std::span<const std::uint8_t>(bad).first(bad.size() - 32));
    std::memcpy(bad.data() + bad.size() - 32, h.bytes.data(), 32);
    JAGE_CHECK(!st::WorldIndex::parse(bad, x, error) && error.find("version " + std::to_string(st::kIndexVersion + 1)) != std::string::npos);
    bad.assign(r.bytes.begin(), r.bytes.begin() + 90);
    JAGE_CHECK(!st::WorldIndex::parse(bad, x, error));
    // the JSON twin carries every chunk and the hash
    const j::Value json = st::index_json(w);
    JAGE_CHECK(json.find("chunks")->as_array().size() == 16 && json.find("sha256")->as_string() == w.hash().hex() && json.find("portals")->as_int() == 24);
    (void)p::remove_directory(folder);
}

// cell_of on 10^6 seeded positions, every fourth on a border and every eighth one ulp beside it, equals a brute-force search on two grids
JAGE_TEST(index, cell_of_equals_a_brute_force_search_on_a_million_positions_with_borders) {
    struct Grid { double ox, oz, cell; std::uint32_t nx, nz; };
    for (const Grid& g : {Grid{-8192, -8192, 512, 32, 32}, Grid{0.3, -0.7, 0.1, 7, 5}}) {
        const jage::test::TempDir folder_dir = fresh("cells");
        const std::string& folder = folder_dir.path();
        JAGE_CHECK(empty_world(folder, g.ox, g.oz, g.cell, g.nx, g.nz));
        st::BuildResult r;
        st::WorldIndex w;
        std::string error;
        JAGE_CHECK(build(folder, r) && st::WorldIndex::parse(r.bytes, w, error));
        JAGE_CHECK(r.absent == g.nx * g.nz && w.chunk_count() == g.nx * g.nz && w.portal_count() == g.nx * (g.nz - 1) + g.nz * (g.nx - 1));
        std::vector<double> xs(1'000'000), zs(1'000'000);
        std::uint64_t seed = 1;
        const auto coordinate = [&](std::size_t i, double origin, std::uint32_t n) {
            const auto border = static_cast<std::int32_t>(next_unit(seed) * (n + 3)) - 1;
            const double b = origin + static_cast<double>(border) * g.cell;
            if (i % 8 == 0) return std::nextafter(b, next_unit(seed) < 0.5 ? -1e300 : 1e300);
            if (i % 4 == 0) return b;
            return origin - g.cell + next_unit(seed) * (n + 2) * g.cell;
        };
        for (std::size_t i = 0; i < xs.size(); ++i) { xs[i] = coordinate(i, g.ox, g.nx); zs[i] = coordinate(i + 1, g.oz, g.nz); }
        std::size_t wrong = 0, inside = 0;
        for (std::size_t i = 0; i < xs.size(); ++i) {
            const std::int32_t bx = brute(xs[i], g.ox, g.cell, static_cast<std::int32_t>(g.nx)), bz = brute(zs[i], g.oz, g.cell, static_cast<std::int32_t>(g.nz));
            const std::uint32_t expected = bx < 0 || bz < 0 ? st::kNoChunk : static_cast<std::uint32_t>(bz) * g.nx + static_cast<std::uint32_t>(bx);
            if (w.cell_of(xs[i], zs[i]) != expected) ++wrong;
            inside += expected != st::kNoChunk ? 1 : 0;
        }
        JAGE_CHECK(wrong == 0 && inside > 300'000);
        // the cost per call, measured over the same million positions (reported, never asserted)
        std::uint64_t sum = 0;
        const std::int64_t t0 = p::thread_cpu_ns();
        for (int round = 0; round < 5; ++round) for (std::size_t i = 0; i < xs.size(); ++i) sum += w.cell_of(xs[i], zs[i]);
        const std::int64_t t1 = p::thread_cpu_ns();
        std::printf("cell_of: %.2f ns per call over %zu positions, %u x %u cells of %g m (checksum %llu)\n", static_cast<double>(t1 - t0) / (5.0 * static_cast<double>(xs.size())), xs.size(), g.nx, g.nz, g.cell, static_cast<unsigned long long>(sum));
        JAGE_CHECK(w.cell_of(std::nan(""), 0.0) == st::kNoChunk && w.cell_of(1e300, 0.0) == st::kNoChunk && w.cell_of(-1e300, 0.0) == st::kNoChunk);
        (void)p::remove_directory(folder);
    }
}

// chunks_wanted returns exactly the chunks whose grown cover holds the cell, far-reaching ones included, for every cell and radius 0 to 2
JAGE_TEST(index, chunks_wanted_equals_a_scan_of_every_cover) {
    const jage::test::TempDir folder_dir = fresh("wanted");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    st::BuildResult r;
    st::WorldIndex w;
    std::string error;
    JAGE_CHECK(generate(folder, small_spec(), report) && build(folder, r) && st::WorldIndex::parse(r.bytes, w, error));
    JAGE_CHECK(w.far_reaching().size() == 1 && w.far_reaching()[0] == report.far_reaching[0] && r.far_reaching == 1);
    const st::CellRange whole = w.covered(report.far_reaching[0]);
    JAGE_CHECK(whole.x0 == 0 && whole.z0 == 0 && whole.x1 == 3 && whole.z1 == 3);
    std::vector<std::uint32_t> got;
    for (std::int32_t radius = 0; radius <= 2; ++radius)
        for (std::int32_t z = -3; z < 7; ++z)
            for (std::int32_t x = -3; x < 7; ++x) {
                w.chunks_wanted(x, z, radius, got);
                std::vector<std::uint32_t> expected;
                for (std::uint32_t c = 0; c < w.chunk_count(); ++c) {
                    const st::CellRange cr = w.covered(c);
                    if (x >= cr.x0 - radius && x <= cr.x1 + radius && z >= cr.z0 - radius && z <= cr.z1 + radius) expected.push_back(c);
                }
                JAGE_CHECK(got == expected);
            }
    (void)p::remove_directory(folder);
}

// one reference into another chunk is one error naming both chunks; into the always-loaded set none; dangling ones and duplicates are errors
JAGE_TEST(validate, a_cross_chunk_reference_is_one_issue_naming_both_chunks) {
    const jage::test::TempDir folder_dir = fresh("cross");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    JAGE_CHECK(generate(folder, small_spec(), report));
    st::BuildResult clean;
    JAGE_CHECK(build(folder, clean));
    JAGE_CHECK(clean.errors() == 0 && clean.outliers == 1 && count_issues(clean, "outside the world", false) == 1);
    sc::Document a, b, always;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(a.load(chunk_dir(folder, "001_002"), issues) && b.load(chunk_dir(folder, "003_000"), issues) && always.load(p::join(folder, "scenes/world"), issues));
    a.create("into-b", {}).components["FollowCamera"] = follow(b.find(b.roots().front())->stable);
    a.create("into-world", {}).components["FollowCamera"] = follow(always.find(always.roots().front())->stable);
    JAGE_CHECK(a.save(a.directory(), issues));
    st::BuildResult r;
    JAGE_CHECK(build(folder, r));
    JAGE_CHECK(r.errors() == 1 && count_issues(r, "from chunk 001_002", true) == 1 && count_issues(r, "in chunk 003_000", true) == 1);
    JAGE_CHECK(r.issues.back().chunk == "world/001_002" && r.issues.back().issue.entity == "into-b" && r.issues.back().issue.field == "target");
    // a stable id nobody holds, a local id the chunk lacks, a stable id held twice, the always-loaded set pointing into a chunk
    a.create("nowhere", {}).components["FollowCamera"] = follow(0x7777777777777777ull);
    a.create("dangling", {}).components["FollowCamera"] = j::Value(j::Object{{"target", j::Value("zzzzzz")}});
    a.create("twin", {}, {}, b.find(b.roots().front())->stable);
    always.create("needs-chunk", {}).components["FollowCamera"] = follow(a.find(a.roots().front())->stable);
    JAGE_CHECK(a.save(a.directory(), issues) && always.save(always.directory(), issues));
    JAGE_CHECK(build(folder, r));
    JAGE_CHECK(count_issues(r, "no chunk and no always-loaded object holds", true) == 1);
    JAGE_CHECK(count_issues(r, "references local id zzzzzz", true) == 1);
    JAGE_CHECK(count_issues(r, "is also held by", true) == 1);
    JAGE_CHECK(count_issues(r, "the always-loaded set references", true) == 1);
    JAGE_CHECK(r.names.whole && r.names.gone == std::vector<std::string>{"world/001_002"});
    (void)p::remove_directory(folder);
}

// A stand-in names its chunk by the folder's name; a name no chunk has is one issue that names the object.
JAGE_TEST(validate, a_stand_in_of_a_chunk_the_world_does_not_have_is_one_issue) {
    const jage::test::TempDir folder_dir = fresh("stand-in");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    JAGE_CHECK(generate(folder, small_spec(), report));
    sc::Document always;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(always.load(p::join(folder, "scenes/world"), issues));
    always.create("Far hill", {}).components["ChunkStandIn"] = j::Value(j::Object{{"chunk", j::Value("001_002")}});
    always.create("Far ghost", {}).components["ChunkStandIn"] = j::Value(j::Object{{"chunk", j::Value("099_002")}});
    JAGE_CHECK(always.save(always.directory(), issues));
    st::BuildResult r;
    JAGE_CHECK(build(folder, r));
    JAGE_CHECK(r.errors() == 1 && count_issues(r, "stands in for \"099_002\"", true) == 1);
    JAGE_CHECK(r.issues.back().chunk == "world" && r.issues.back().issue.entity == "Far ghost" && r.issues.back().issue.component == "ChunkStandIn");
    (void)p::remove_directory(folder);
}

// Bug: a field of a newer engine on one object was an error of the world: validate, the conversion and jage build refused it
JAGE_TEST(validate, a_field_no_code_declares_is_a_warning_and_every_other_fault_stays_an_error) {
    const jage::test::TempDir folder_dir = fresh("unknown-field");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    JAGE_CHECK(generate(folder, small_spec(), report));
    const auto collider = [](const char* name, j::Value value) { j::Value c(j::Object{{"shape", j::Value("Box")}}); c.set(name, std::move(value)); return c; };
    const std::string chunk = chunk_dir(folder, "001_002"), state = p::join(folder, "cache/world.state");
    std::vector<sc::Issue> issues;
    sc::Document d;
    JAGE_CHECK(d.load(chunk, issues));
    sc::Entity& rock = d.create("Rock", {});
    const std::string file = "chunks/001_002/objects/" + rock.id.str() + ".json";
    rock.components["Collider"] = collider("softness", j::Value(0.5));
    JAGE_CHECK(d.save(chunk, issues, false));
    const auto unknown = [](const st::BuildResult& r) { std::vector<const st::BuildIssue*> out; for (const st::BuildIssue& i : r.issues) if (i.issue.unknown_field) out.push_back(&i); return out; };
    // the second time the chunk is read again, since the next code may know the field
    for (int run = 0; run < 2; ++run) {
        st::BuildResult r;
        JAGE_CHECK(build(folder, r, 2, state) && r.errors() == 0 && r.refusals() == 0 && r.parsed == (run == 0 ? 16u : 1u));
        const std::vector<const st::BuildIssue*> said = unknown(r);
        JAGE_CHECK(said.size() == 1);
        if (said.size() != 1) continue;
        const sc::Issue& i = said[0]->issue;
        std::printf("    %s\n", said[0]->text().c_str());
        JAGE_CHECK(!said[0]->error && i.file.ends_with(file) && i.entity == "Rock" && i.component == "Collider" && i.field == "softness");
    }
    // 10,000 of them are one line with their count
    for (int n = 0; n < 9'999; ++n) d.create("Rock", {}).components["Collider"] = collider("softness", j::Value(0.5));
    JAGE_CHECK(d.save(chunk, issues, false));
    st::BuildResult many;
    JAGE_CHECK(build(folder, many, 2, state) && many.errors() == 0 && unknown(many).size() == 1 && unknown(many)[0]->issue.message.ends_with("on this and 9999 more objects"));
    // a wrong value, an unknown component and an object file that is gone stay errors
    sc::Document broken;
    issues.clear();
    JAGE_CHECK(broken.load(chunk_dir(folder, "003_000"), issues) && issues.empty());
    broken.create("Wrong", {}).components["Collider"] = collider("size", j::Value("wide"));
    broken.create("Nobodys", {}).components["NobodyWroteThis"] = collider("size", j::Value(1.0));
    const sc::LocalId gone = broken.create("Gone", {}).id;
    JAGE_CHECK(broken.save(broken.directory(), issues, false) && p::remove_file(p::join(broken.directory(), "objects/" + gone.str() + ".json")));
    st::BuildResult r;
    JAGE_CHECK(build(folder, r, 2, state) && r.errors() == 3 && count_issues(r, "unknown component", true) == 1 && count_issues(r, "field size", true) == 1 && count_issues(r, gone.str().c_str(), true) == 1);
    // a component of a newer version still refuses its chunk, with a field no code declares beside it
    const std::string ahead = p::join(folder, "scenes/world/" + file);
    std::string text;
    JAGE_CHECK(p::read_text(ahead, text) && text.find("\"softness\"") != std::string::npos);
    if (text.find("\"softness\"") == std::string::npos) return;
    text.insert(text.find("\"softness\""), "\"$v\": 99, ");
    JAGE_CHECK(p::write_text(ahead, text));
    st::BuildResult newer;
    JAGE_CHECK(build(folder, newer, 2, state) && newer.newer == std::vector<std::string>{"001_002"} && count_issues(newer, "of a newer engine", true) == 1 && unknown(newer).empty());
}

// Bug: with the project opened through a link the warning named no file, since the prefab is read by its real path
JAGE_TEST(validate, a_field_no_code_declares_in_a_prefab_names_the_prefabs_file_through_a_link_too) {
    const jage::test::TempDir folder_dir = fresh("unknown-in-prefab"), link_dir = fresh("unknown-in-prefab-link");
    const std::string& folder = folder_dir.path();
    const std::string opened = p::join(link_dir.path(), "opened");
    sc::WorldReport report;
    std::string error;
    std::vector<sc::Issue> issues;
    sc::Project project;
    JAGE_CHECK(generate(folder, small_spec(), report) && project.open(folder, error));
    JAGE_CHECK(project.add_document("inner", "prefab", false, false, &error) && project.add_document("outer", "prefab", false, false, &error));
    const auto place = [](sc::Document& d, const char* name, const char* prefab, sc::Override with) -> sc::LocalId {
        sc::Entity& e = d.create(name, {});
        e.components["Transform"] = j::Value(j::Object{});
        e.prefab = std::make_unique<sc::PrefabInstance>();
        e.prefab->path = prefab;
        e.prefab->overrides.push_back(std::move(with));
        return e.id;
    };
    sc::Document inner, outer, chunk;
    inner.set_kind(sc::DocumentKind::Prefab);
    outer.set_kind(sc::DocumentKind::Prefab);
    sc::Entity& lamp = inner.create("Lamp", {});
    lamp.components["Transform"] = j::Value(j::Object{});
    lamp.components["Collider"] = j::Value(j::Object{{"shape", j::Value("Box")}});
    const sc::LocalId held = place(outer, "Held", "prefabs/inner", sc::Override{"Collider/softness", j::Value(0.5)});
    JAGE_CHECK(project.save_document("inner", inner, issues, error) && project.save_document("outer", outer, issues, error) && project.save(error));
    JAGE_CHECK(project.load_document("world/000_000", chunk, issues, error));
    (void)place(chunk, "Placed", "prefabs/outer", sc::Override{"Transform/scale", j::Value(j::Array{j::Value(2.0), j::Value(2.0), j::Value(2.0)})});
    JAGE_CHECK(project.save_document("world/000_000", chunk, issues, error));
    JAGE_CHECK(p::create_directories(link_dir.path()) && p::create_directory_link(folder, opened));
    const std::string named = "(prefabs/outer/objects/" + held.str() + ".json)";
    for (const std::string& root : {p::resolved_path(folder), opened}) {
        st::BuildResult r;
        JAGE_CHECK(build(root, r) && r.errors() == 0);
        for (const st::BuildIssue& i : r.issues) if (i.issue.unknown_field) std::printf("    %s: %s\n", root == opened ? "opened" : "project", i.text().c_str());
        JAGE_CHECK(count_issues(r, named.c_str(), false) == 1);
    }
    (void)p::remove_link(opened);
    (void)p::remove_directory(folder);
}

// a corrupt chunk.json is one issue; the chunk is marked failed and every other chunk is indexed; a stray directory and an unknown layer are issues
JAGE_TEST(validate, a_corrupt_chunk_is_one_issue_and_the_others_are_indexed) {
    const jage::test::TempDir folder_dir = fresh("corrupt");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    JAGE_CHECK(generate(folder, small_spec(), report));
    JAGE_CHECK(p::write_text(p::join(chunk_dir(folder, "002_002"), "chunk.json"), "{ \"format\": \"jage-scene\", "));
    st::BuildResult r;
    st::WorldIndex w;
    std::string error;
    JAGE_CHECK(build(folder, r) && st::WorldIndex::parse(r.bytes, w, error));
    JAGE_CHECK(r.errors() == 1 && r.failed == 1 && count_issues(r, "world/002_002: error", true) == 1);
    JAGE_CHECK((w.record(10).flags & st::flags::kFailed) != 0 && w.record(10).entities == 0);
    JAGE_CHECK(r.entities == 160 - report.entities[10]);
    for (std::uint32_t k = 0; k < 16; ++k) if (k != 10) JAGE_CHECK(w.record(k).entities == report.entities[k] && (w.record(k).flags & st::flags::kFailed) == 0);
    JAGE_CHECK(p::create_directories(chunk_dir(folder, "stray")));
    sc::Document c;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(c.load(chunk_dir(folder, "000_001"), issues));
    c.set_layer("roads");
    JAGE_CHECK(c.save(c.directory(), issues));
    JAGE_CHECK(build(folder, r));
    JAGE_CHECK(r.errors() == 3 && count_issues(r, "not a chunk of this world", true) == 1 && count_issues(r, "unknown layer roads", true) == 1);
    (void)p::remove_directory(folder);
}

JAGE_TEST(validate, a_terrain_border_that_differs_refuses_the_world_and_a_world_without_terrain_skips_the_check) {
    const jage::test::TempDir folder_dir = fresh("terrain-border");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    sc::WorldSpec spec = small_spec();
    JAGE_CHECK(generate(folder, spec, report));
    st::BuildResult r;
    JAGE_CHECK(build(folder, r) && r.errors() == 0 && !r.terrain.terrain && r.terrain.borders_compared == 0);
    (void)p::remove_directory(folder);
    spec.terrain = 9;
    JAGE_CHECK(generate(folder, spec, report));
    JAGE_CHECK(build(folder, r) && r.errors() == 0 && r.terrain.ok() && r.terrain.borders_compared == 24 && r.terrain.corners_compared == 9);
    std::vector<std::uint8_t> bytes;
    const std::string file = p::join(chunk_dir(folder, "001_002"), "terrain.heights");
    JAGE_CHECK(p::read_file(file, bytes));
    float h;
    std::memcpy(&h, bytes.data() + 64 + 3 * 4, 4);
    h += h > 32.0f ? -1.0f : 1.0f;
    std::memcpy(bytes.data() + 64 + 3 * 4, &h, 4);
    JAGE_CHECK(p::write_file(file, bytes));
    JAGE_CHECK(build(folder, r));
    JAGE_CHECK(r.errors() == 1 && count_issues(r, "border world/001_001 | 001_002", true) == 1);
    (void)p::remove_directory(folder);
}

// Bug: every editor start hashed each chunk directory's files and read every terrain tile again, the world unchanged
JAGE_TEST(validate, settled_stamps_as_last_time_keep_each_digest_and_the_terrain_report_unread) {
    const jage::test::TempDir folder_dir = fresh("settled-stamps");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    sc::WorldSpec spec = small_spec();
    spec.terrain = 9;
    JAGE_CHECK(generate(folder, spec, report));
    const std::int64_t hour_ago = p::wall_ns() - 3'600'000'000'000;
    std::vector<std::string> stack{chunk_dir(folder, "")};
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
    const std::string state = p::join(folder, "cache/world.state");
    st::BuildResult first, second, edited;
    JAGE_CHECK(build(folder, first, 2, state) && build(folder, second, 2, state));
    std::printf("    directories hashed: %u then %u of 16, terrain report kept %d\n", first.hashed, second.hashed, second.terrain_reused ? 1 : 0);
    JAGE_CHECK(first.hashed == 16 && second.hashed == 0 && second.terrain_reused && second.bytes == first.bytes && second.terrain.aprons == first.terrain.aprons && second.terrain.borders_equal == 24);
    // a changed tile, its modification time set back, moves its directory's stamps: that one is hashed and read again, the others' samples come from the record
    const std::string file = p::join(chunk_dir(folder, "001_002"), "terrain.heights");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(file, bytes));
    float h;
    std::memcpy(&h, bytes.data() + 64 + 3 * 4, 4);
    h += h > 32.0f ? -1.0f : 1.0f;
    std::memcpy(bytes.data() + 64 + 3 * 4, &h, 4);
    JAGE_CHECK(p::write_file(file, bytes) && p::set_modified_time(file, hour_ago));
    JAGE_CHECK(build(folder, edited, 2, state));
    JAGE_CHECK(edited.hashed == 1 && !edited.terrain_reused && edited.errors() == 1 && count_issues(edited, "border world/001_001 | 001_002", true) == 1);
    st::BuildResult cold;
    JAGE_CHECK(build(folder, cold, 3));
    const auto same = [](const jage::terrain::ValidateReport& a, const jage::terrain::ValidateReport& b) {
        bool files = a.files.size() == b.files.size();
        for (std::size_t k = 0; files && k < a.files.size(); ++k)
            files = a.files[k].heights == b.files[k].heights && a.files[k].paint == b.files[k].paint && a.files[k].holes == b.files[k].holes && a.files[k].sculpt == b.files[k].sculpt && a.files[k].cells == b.files[k].cells &&
                    a.files[k].blend == b.files[k].blend;
        return files && a.aprons == b.aprons && a.errors == b.errors && a.tiles == b.tiles && a.paint == b.paint && a.holes == b.holes && a.hole_quads == b.hole_quads && a.off_grid == b.off_grid &&
               a.borders_equal == b.borders_equal && a.corners_equal == b.corners_equal && a.samples_compared == b.samples_compared && a.samples_differing == b.samples_differing &&
               a.min_height == b.min_height && a.max_height == b.max_height;
    };
    std::printf("    terrain tiles read: %u, after one changed %u, without a state %u\n", first.tiles_read, edited.tiles_read, cold.tiles_read);
    JAGE_CHECK(first.tiles_read == 16 && edited.tiles_read == 1 && cold.tiles_read == 16 && edited.bytes == cold.bytes && same(edited.terrain, cold.terrain));
    // a record cut short, and one of another terrain block, give no tile
    const std::string record = state + ".tiles";
    const auto after_touch = [&](st::BuildResult& r) { return p::set_modified_time(file, p::wall_ns() - 7'200'000'000'000) && build(folder, r, 2, state); };
    JAGE_CHECK(p::read_file(record, bytes) && bytes.size() > 200);
    const std::vector<std::uint8_t> whole = bytes;
    bytes.resize(100);
    st::BuildResult cut, other;
    JAGE_CHECK(p::write_file(record, bytes) && after_touch(cut) && cut.tiles_read == 16 && same(cut.terrain, cold.terrain));
    bytes = whole;
    bytes[8] ^= 1;
    JAGE_CHECK(p::write_file(record, bytes) && p::set_modified_time(file, hour_ago) && build(folder, other, 2, state) && other.tiles_read == 16 && same(other.terrain, cold.terrain));
}

JAGE_TEST(validate, the_world_state_rebuilds_once_for_flow_dependencies) {
    const jage::test::TempDir folder_dir = fresh("flow-state");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    JAGE_CHECK(generate(folder, small_spec(), report));
    const std::string state = p::join(folder, "cache/world.state");
    st::BuildResult first, upgraded, warm;
    JAGE_CHECK(build(folder, first, 2, state));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(state, bytes) && bytes.size() >= 12);
    if (bytes.size() < 12) return;
    bytes[8] -= 1;  // the version before
    JAGE_CHECK(p::write_file(state, bytes));
    JAGE_CHECK(build(folder, upgraded, 2, state) && upgraded.parsed == 16 && upgraded.reused == 0);
    JAGE_CHECK(build(folder, warm, 2, state) && warm.parsed == 0 && warm.reused == 16);
    JAGE_CHECK(first.bytes == upgraded.bytes && upgraded.bytes == warm.bytes);
}

// with the state, an edited object re-reads one chunk, changes one record and gives the bytes of a cold build
JAGE_TEST(validate, an_edited_object_rereads_one_chunk_and_changes_one_record) {
    const jage::test::TempDir folder_dir = fresh("incremental");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    JAGE_CHECK(generate(folder, small_spec(), report));
    const std::string state = p::join(folder, "cache/world.state");
    st::BuildResult first, second, edited, cold;
    JAGE_CHECK(build(folder, first, 2, state) && build(folder, second, 3, state));
    JAGE_CHECK(first.parsed == 16 && second.reused == 16 && second.parsed == 0 && first.bytes == second.bytes && first.issues.size() == second.issues.size());
    sc::Document d;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.load(chunk_dir(folder, "001_001"), issues));
    sc::Entity* e = d.find(d.roots().back());
    e->name = "renamed";
    JAGE_CHECK(d.save(d.directory(), issues));
    JAGE_CHECK(build(folder, edited, 2, state) && build(folder, cold, 1));
    JAGE_CHECK(edited.parsed == 1 && edited.reused == 15 && edited.bytes == cold.bytes && edited.bytes != first.bytes);
    st::WorldIndex a, b;
    std::string error;
    JAGE_CHECK(st::WorldIndex::parse(first.bytes, a, error) && st::WorldIndex::parse(edited.bytes, b, error));
    std::size_t changed = 0;
    for (std::uint32_t k = 0; k < 16; ++k) changed += std::memcmp(&a.record(k), &b.record(k), sizeof(st::ChunkRecord)) != 0 ? 1 : 0;
    JAGE_CHECK(changed == 1 && std::memcmp(&a.record(5), &b.record(5), sizeof(st::ChunkRecord)) != 0);
    (void)p::remove_directory(folder);
}

// The package section's length against its targets: 4 294 705 160 lists of 4 295 229 448 bytes wrap to 2^64 + 64 in a product.
JAGE_TEST(index, a_package_section_whose_size_wraps_in_64_bits_is_refused) {
    JAGE_CHECK(!st::detail::package_section_holds(4'294'705'160ull, 64, 4'295'229'448ull));
    JAGE_CHECK(!st::detail::package_section_holds(4, 4 * 24, 24) && !st::detail::package_section_holds(1, 0, 0));
    JAGE_CHECK(st::detail::package_section_holds(3, 3 * 24, 24) && st::detail::package_section_holds(0, 0, 24));
}

// Version 5 records sorted deduplicated chunk materials plus HLOD/CDLOD terrain flags in section 7, survives index_with_packages, and v1-v4 remain readable.
JAGE_TEST(index, version_5_records_materials_hlod_and_terrain_and_reads_pre_v5_back) {
    const jage::test::TempDir tmp = fresh("v5-materials");
    const std::string& folder = tmp.path();
    sc::WorldSpec spec = small_spec();
    spec.terrain = 17;
    sc::WorldReport report;
    JAGE_CHECK(generate(folder, spec, report));
    // Add MeshRenderer materials across two chunks and a baked HLOD proxy folder.
    for (const auto& [chunk, mat_hex] : std::vector<std::pair<std::string, std::string>>{{"000_000", "0000000000001234"}, {"001_001", "000000000000abcd"}}) {
        sc::Document d;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(d.load(chunk_dir(folder, chunk.c_str()), issues));
        sc::Entity* e = d.find(d.roots().front());
        e->components["MeshRenderer"] = j::Value(j::Object{{"material", j::Value(mat_hex)}});
        JAGE_CHECK(d.save(d.directory(), issues));
    }
    const std::string hlod_dir = p::join(folder, "scenes/world/hlod/000_000");
    JAGE_CHECK(p::create_directories(hlod_dir) && p::write_text(p::join(hlod_dir, "index.json"), "{}"));
    st::BuildResult r;
    JAGE_CHECK(build(folder, r));
    st::WorldIndex w;
    std::string error;
    JAGE_CHECK(st::WorldIndex::parse(r.bytes, w, error));
    JAGE_CHECK(w.version() == st::kIndexVersionFlippedMaterials && w.has_materials() && w.has_hlod() && w.has_terrain_cdlod());
    JAGE_CHECK(w.materials().size() == 2 && w.materials()[0].material_id == 0x1234ull && w.materials()[0].layout_hash == 0 && w.materials()[1].material_id == 0xabcdull && w.materials()[1].layout_hash == 0);
    // index_with_packages keeps version 5 and section 7 intact.
    std::vector<std::uint8_t> with;
    st::TargetPackages tp;
    tp.chunks.resize(w.unit_count());
    st::WorldIndex back;
    JAGE_CHECK(st::index_with_packages(r.bytes, std::span<const st::TargetPackages>(&tp, 1), with, error) && st::WorldIndex::parse(with, back, error));
    JAGE_CHECK(back.version() == st::kIndexVersionFlippedMaterials && back.has_materials() && back.has_hlod() && back.has_terrain_cdlod() && back.materials().size() == 2);
    // Synthesize a valid v1 index (drop section 7, keep sections 1..4) and verify pre-v5 parsing still succeeds.
    std::vector<std::uint8_t> v1(r.bytes.begin(), r.bytes.begin() + static_cast<std::ptrdiff_t>(st::kHeaderBytes));
    const std::uint32_t ver1 = st::kIndexVersionPlain, sec4 = 4;
    std::memcpy(v1.data() + 8, &ver1, 4);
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
    const jage::core::Sha256 h = jage::core::sha256(v1);
    v1.insert(v1.end(), h.bytes.begin(), h.bytes.end());
    st::WorldIndex old;
    JAGE_CHECK(st::WorldIndex::parse(v1, old, error));
    JAGE_CHECK(old.version() == st::kIndexVersionPlain && !old.has_materials() && old.materials().empty() && !old.has_hlod() && !old.has_terrain_cdlod());
}

// Section 8 (FlippedMaterials): records det < 0 materials from chunks, always-loaded, and prefabs; prefab edits invalidate world.state; v5 indexes still read.
JAGE_TEST(index, v6_flipped_materials_prefab_invalidation_and_v5_compat) {
    const jage::test::TempDir folder_dir = fresh("v6-flipped");
    const std::string& folder = folder_dir.path();
    sc::WorldSpec spec = small_spec();
    sc::WorldReport wr;
    std::string error;
    JAGE_CHECK(generate(folder, spec, wr));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    // create a prefab with material 0x2222
    JAGE_CHECK(project.add_document("p", "prefab", false, false, &error));
    sc::Document pf;
    pf.set_kind(sc::DocumentKind::Prefab);
    sc::Entity& pe = pf.create("P", {});
    pe.components["Transform"] = j::Value(j::Object{});
    pe.components["MeshRenderer"] = j::Value(j::Object{{"material", j::Value("0000000000002222")}});
    std::vector<sc::Issue> issues;
    JAGE_CHECK(project.save_document("p", pf, issues, error));
    JAGE_CHECK(project.save(error));
    // always-loaded world entity with det < 0 carrying material 0x1111
    sc::Document wdoc;
    JAGE_CHECK(project.load_document("world", wdoc, issues, error));
    sc::Entity& ae = wdoc.create("AlwaysFlipped", {});
    ae.components["Transform"] = j::Value(j::Object{{"scale", j::Value(j::Array{j::Value(-1.0), j::Value(1.0), j::Value(1.0)})}});
    ae.components["MeshRenderer"] = j::Value(j::Object{{"material", j::Value("0000000000001111")}});
    JAGE_CHECK(project.save_document("world", wdoc, issues, error));
    // chunk 000_000: an AffineTransform entity with det < 0 on material 0x3333, and a mirrored prefab instance
    sc::Document cdoc;
    JAGE_CHECK(project.load_document("world/000_000", cdoc, issues, error));
    sc::Entity& fe = cdoc.create("ChunkFlipped", {});
    j::Array am;
    for (const double v : {-1.0, 0.0, 0.0, 0.4, 1.0, 0.0, 0.0, 0.0, 1.0, 10.0, 1.0, 10.0}) am.emplace_back(v);
    fe.components["AffineTransform"] = j::Value(j::Object{{"matrix", j::Value(std::move(am))}});
    fe.components["MeshRenderer"] = j::Value(j::Object{{"material", j::Value("0000000000003333")}});
    sc::Entity& pinst = cdoc.create("PrefabFlipped", {});
    pinst.components["Transform"] = j::Value(j::Object{{"scale", j::Value(j::Array{j::Value(-1.0), j::Value(1.0), j::Value(1.0)})}});
    pinst.prefab = std::make_unique<sc::PrefabInstance>();
    pinst.prefab->path = "prefabs/p";
    // unmirrored prefab instance with override that mirrors the root scale and swaps material to 0x5555
    sc::Entity& pov = cdoc.create("PrefabOverrideFlipped", {});
    pov.components["Transform"] = j::Value(j::Object{});
    pov.prefab = std::make_unique<sc::PrefabInstance>();
    pov.prefab->path = "prefabs/p";
    pov.prefab->overrides.push_back(sc::Override{"Transform/scale", j::Value(j::Array{j::Value(-1.0), j::Value(1.0), j::Value(1.0)})});
    pov.prefab->overrides.push_back(sc::Override{"MeshRenderer/material", j::Value("0000000000005555")});
    JAGE_CHECK(project.save_document("world/000_000", cdoc, issues, error));
    st::BuildResult r1;
    JAGE_CHECK(build(folder, r1));
    st::WorldIndex w1;
    JAGE_CHECK(st::WorldIndex::parse(r1.bytes, w1, error));
    JAGE_CHECK(w1.version() == st::kIndexVersionFlippedMaterials && w1.has_flipped() && w1.flipped_materials().size() == 4);
    JAGE_CHECK(w1.flipped_materials()[0].material_id == 0x1111ull && w1.flipped_materials()[1].material_id == 0x2222ull &&
               w1.flipped_materials()[2].material_id == 0x3333ull && w1.flipped_materials()[3].material_id == 0x5555ull);
    // edit prefab material to 0x4444: world.state is outdated even though chunk files did not change
    pf.find(pe.id)->components["MeshRenderer"] = j::Value(j::Object{{"material", j::Value("0000000000004444")}});
    JAGE_CHECK(project.save_document("p", pf, issues, error));
    st::BuildResult r2;
    JAGE_CHECK(build(folder, r2));
    st::WorldIndex w2;
    JAGE_CHECK(st::WorldIndex::parse(r2.bytes, w2, error));
    JAGE_CHECK(w2.flipped_materials().size() == 4 && w2.flipped_materials()[2].material_id == 0x4444ull && w2.flipped_materials()[3].material_id == 0x5555ull);
    // synthesize a v5 index (drop section 8 and kHasFlipped bit) and verify backward-compat read
    const std::uint32_t secs_total = [&] { std::uint32_t n = 0; std::memcpy(&n, r2.bytes.data() + 20, 4); return n; }();
    std::vector<std::uint8_t> v5(r2.bytes.begin(), r2.bytes.begin() + static_cast<std::ptrdiff_t>(st::kHeaderBytes));
    const std::uint32_t ver5 = st::kIndexVersionMaterials, secs_v5 = secs_total - 1;
    std::memcpy(v5.data() + 8, &ver5, 4);
    std::memcpy(v5.data() + 20, &secs_v5, 4);
    v5.resize(st::kHeaderBytes + secs_v5 * st::kSectionEntryBytes, 0);
    std::uint32_t slot = 0;
    for (std::uint32_t s = 0; s < secs_total; ++s) {
        std::uint32_t e[4]{};
        std::memcpy(e, r2.bytes.data() + st::kHeaderBytes + s * st::kSectionEntryBytes, 16);
        if (e[0] == static_cast<std::uint32_t>(st::Section::FlippedMaterials)) continue;
        while (v5.size() % 8 != 0) v5.push_back(0);
        const auto off = static_cast<std::uint32_t>(v5.size());
        v5.insert(v5.end(), r2.bytes.begin() + static_cast<std::ptrdiff_t>(e[2]), r2.bytes.begin() + static_cast<std::ptrdiff_t>(e[2] + e[3]));
        if (e[0] == static_cast<std::uint32_t>(st::Section::Materials)) {
            std::uint32_t mf = 0;
            std::memcpy(&mf, v5.data() + off, 4);
            mf &= ~st::material_flags::kHasFlipped;
            std::memcpy(v5.data() + off, &mf, 4);
        }
        e[2] = off;
        std::memcpy(v5.data() + st::kHeaderBytes + slot * st::kSectionEntryBytes, e, 16);
        ++slot;
    }
    while (v5.size() % 8 != 0) v5.push_back(0);
    const jage::core::Sha256 h5 = jage::core::sha256(v5);
    v5.insert(v5.end(), h5.bytes.begin(), h5.bytes.end());
    st::WorldIndex w5;
    JAGE_CHECK(st::WorldIndex::parse(v5, w5, error));
    JAGE_CHECK(w5.version() == st::kIndexVersionMaterials && w5.has_materials() && !w5.has_flipped() && w5.flipped_materials().empty());
    (void)p::remove_directory(folder);
}
