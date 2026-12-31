// Interest over a streamed world's chunks against the grid (manual 27, "Interest").
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/core/geo.hpp"
#include "jage/core/rng.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/bench.hpp"
#include "jage/replication/interest.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/test/test.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

namespace {

// The large-world grid in its Unity space: 32 x 32 chunks of 512 m from -8192, one entity a chunk.
bool large_world_index(const jage::test::TempDir& dir, std::string& path, streaming::WorldIndex& index) {
    physics::link_physics_components();
    const std::string& folder = dir.path();
    scene::WorldSpec spec;
    spec.origin_x = spec.origin_z = -8192;
    spec.entities = scene::Distribution{1, 1, 1, 1, 1024};
    spec.colliders = scene::Distribution{1, 1, 1, 1, 1024};
    scene::WorldReport report;
    scene::Project project;
    streaming::BuildResult built;
    std::string error;
    if (!scene::generate_synthetic_world(folder, spec, report, error) || !project.open(folder, error) || !streaming::build_world_index(project, "world", {}, built, error) ||
        !streaming::WorldIndex::parse(built.bytes, index, error)) {
        std::printf("world: %s\n", error.c_str());
        return false;
    }
    path = platform::join(folder, "world.jageworld");
    return platform::write_file(path, built.bytes);
}

}  // namespace

JAGE_TEST(interest, the_chunk_buckets_answer_every_query_as_the_grid_does_and_cost_what_they_cost) {
    const jage::test::TempDir dir("repl-interest", false);
    std::string path;
    streaming::WorldIndex index;
    check(large_world_index(dir, path, index) && index.chunk_count() == 1024 && index.grid().origin_x == -8192.0, "the large-world grid is indexed");
    if (index.chunk_count() != 1024) return;
    // the bench's scene: 1000 ghosts in a 1600 m square, 400 foci, enter 200 m and leave 240 m; four ghosts beyond the grid, two unplaced
    core::Rng rng = core::Rng::stream(7, "replication.interest");
    std::vector<InterestGhost> ghosts(1006);
    for (std::uint32_t i = 0; i < ghosts.size(); ++i) {
        ghosts[i].slot = i;
        ghosts[i].placed = i < 1004;
        ghosts[i].position = {static_cast<float>(rng.uniform(-800.0, 800.0)), static_cast<float>(rng.uniform(0.0, 20.0)), static_cast<float>(rng.uniform(-800.0, 800.0))};
    }
    for (std::uint32_t i = 1000; i < 1004; ++i) ghosts[i].position = {9000.0f + static_cast<float>(i - 1000), 0.0f, -9000.0f};
    // ghosts exactly on chunk borders and one ulp beside them
    ghosts[0].position = {0.0f, 0.0f, 0.0f};
    ghosts[1].position = {512.0f, 0.0f, -512.0f};
    ghosts[2].position = {std::nextafter(512.0f, 0.0f), 0.0f, std::nextafter(-512.0f, 0.0f)};
    std::vector<schema::Vec3> foci(400);
    for (schema::Vec3& f : foci) f = {static_cast<float>(rng.uniform(-900.0, 900.0)), 0.0f, static_cast<float>(rng.uniform(-900.0, 900.0))};
    foci[0] = {9003.0f, 0.0f, -9000.0f};
    Interest grid(200), chunks(200);
    chunks.use_world(index);
    check(grid.kind() == Interest::Kind::Grid && chunks.kind() == Interest::Kind::Streaming, "one type, two kinds");
    std::vector<std::uint32_t> a, b;
    std::int64_t grid_rebuild = 0, chunk_rebuild = 0, grid_query = 0, chunk_query = 0;
    std::uint64_t queries = 0, members = 0;
    bool equal = true;
    const int rounds = 60;
    for (int round = 0; round < rounds; ++round) {
        for (InterestGhost& g : ghosts)
            if (g.slot < 1000 && g.slot > 2) g.position = {g.position.x + static_cast<float>(rng.uniform(-3.0, 3.0)), g.position.y, g.position.z + static_cast<float>(rng.uniform(-3.0, 3.0))};
        std::int64_t t0 = platform::thread_cpu_ns();
        grid.rebuild(ghosts);
        grid_rebuild += platform::thread_cpu_ns() - t0;
        t0 = platform::thread_cpu_ns();
        chunks.rebuild(ghosts);
        chunk_rebuild += platform::thread_cpu_ns() - t0;
        for (const float radius : {240.0f, 200.0f, -1.0f}) {
            for (const schema::Vec3& f : foci) {
                a.clear();
                b.clear();
                t0 = platform::thread_cpu_ns();
                grid.query(f, radius, a);
                const std::int64_t t1 = platform::thread_cpu_ns();
                chunks.query(f, radius, b);
                const std::int64_t t2 = platform::thread_cpu_ns();
                if (radius == 240.0f) {
                    grid_query += t1 - t0;
                    chunk_query += t2 - t1;
                    ++queries;
                    members += a.size();
                }
                std::sort(a.begin(), a.end());
                std::sort(b.begin(), b.end());
                if (a != b) equal = false;
                if (radius < 0) break;
            }
        }
    }
    check(equal, "every query of every round gives the grid's set, the borders and the ghosts beyond the grid included");
    a.clear();
    chunks.query(foci[0], 240.0f, a);
    check(a.size() == 4, "a focus beyond the grid finds the ghosts beyond it");
    check(chunks.cells() >= 9 && chunks.cells() <= 1024, "the populated chunks are counted");
    {
        // a Geodetic world's ghosts and viewers stand by earth-centred places, its chunks in its level frame
        ecs::World earth;
        scene::SceneOrigin& o = *earth.get<scene::SceneOrigin>(earth.create<scene::SceneOrigin>());
        o.ecef = o.frame_ecef = core::geo::to_ecef({54.5, 10.5, 0});
        const scene::GridFrame frame(earth);
        const auto on_earth = [&](const schema::Vec3& p) { return frame.to_world({static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)}); };
        std::vector<InterestGhost> placed = ghosts;
        for (InterestGhost& g : placed) { g.world_position = on_earth(g.position); g.has_world_position = true; g.position = {}; }
        Interest geodetic(200);
        geodetic.use_world(index);
        geodetic.use_geodetic(true);
        geodetic.use_frame(frame);
        geodetic.rebuild(placed);
        bool same = geodetic.cells() == chunks.cells();
        for (const schema::Vec3& f : foci) {
            a.clear();
            b.clear();
            chunks.query(f, 240.0f, a);
            geodetic.query_world(on_earth(f), 240, b);
            std::sort(a.begin(), a.end());
            std::sort(b.begin(), b.end());
            same = same && a == b;
        }
        check(same, "every query of a Geodetic world gives the set of the flat one");
    }
    std::printf("interest per send tick (1004 placed ghosts): rebuild grid %.1f us, chunks %.1f us; per connection query (radius 240 m, %.1f members): grid %.0f ns, chunks %.0f ns\n",
                static_cast<double>(grid_rebuild) / rounds / 1e3, static_cast<double>(chunk_rebuild) / rounds / 1e3, static_cast<double>(members) / static_cast<double>(queries),
                static_cast<double>(grid_query) / static_cast<double>(queries), static_cast<double>(chunk_query) / static_cast<double>(queries));

    // the bench on the streamed world: every tick's interest sets equal the grid's
    BenchOptions o;
    o.clients = 24;
    o.npcs = 80;
    o.seconds = 4;
    o.repeats = 1;
    o.interest_hash = true;
    const BenchReport on_grid = run_bench(o);
    o.world = path;
    const BenchReport on_world = run_bench(o);
    check(on_grid.ok && on_world.ok && on_grid.repeats[0].interest == "grid" && on_world.repeats[0].interest == "streaming", "the bench runs on both");
    check(!on_grid.repeats[0].interest_sequence.empty() && on_grid.repeats[0].interest_sequence == on_world.repeats[0].interest_sequence, "the interest sets hash alike on every tick");
    check(on_grid.repeats[0].kbps_per_client_mean == on_world.repeats[0].kbps_per_client_mean, "the same ghosts go out");
    std::printf("bench %s ticks: interest sequence %s\n", std::to_string(on_world.repeats[0].ticks).c_str(), on_world.repeats[0].interest_sequence.c_str());
}

// A chunk under a street joins a street client's interest only through a door within the hops (the tunnel interior no, the hatch
// interior yes); inside the tunnel interior its ghost and the cell behind its door. Prints a query's cost with doors and without.
JAGE_TEST(interest, a_street_clients_interest_leaves_out_the_ghosts_of_a_chunk_under_it) {
    physics::link_physics_components();
    const jage::test::TempDir folder_tmp_2("interest-graph", false);
    const std::string& folder = folder_tmp_2.path();
    scene::WorldSpec spec;
    spec.count_x = spec.count_z = 8;
    spec.cell = 64;
    spec.entities = scene::Distribution{1, 1, 1, 1, 64};
    spec.colliders = scene::Distribution{1, 1, 1, 1, 64};
    spec.interiors = 2;
    spec.interior_entities = 1;
    scene::WorldReport report;
    scene::Project project;
    streaming::BuildResult built;
    streaming::WorldIndex index;
    std::string error;
    check(scene::generate_synthetic_world(folder, spec, report, error) && project.open(folder, error) && streaming::build_world_index(project, "world", {}, built, error) &&
          streaming::WorldIndex::parse(built.bytes, index, error), "the graph world indexes");
    const std::uint32_t hatch = index.find("interior-000"), tunnel = index.find("interior-001");
    check(hatch != streaming::kNoChunk && tunnel != streaming::kNoChunk && report.interior_doors[1] != report.interior_cells[1], "a hatch and a tunnel interior");
    const auto centre = [&](std::uint32_t c) {
        const streaming::ChunkRecord& r = index.record(c);
        if (index.is_graph(c)) return schema::Vec3{0.5f * (r.min[0] + r.max[0]), 0.5f * (r.min[1] + r.max[1]), 0.5f * (r.min[2] + r.max[2])};
        return schema::Vec3{static_cast<float>((r.x + 0.5) * 64.0), 0.0f, static_cast<float>((r.z + 0.5) * 64.0)};
    };
    // a ghost just under each interior's ceiling, one at each door cell's centre
    std::vector<InterestGhost> ghosts;
    schema::Vec3 under_tunnel = centre(tunnel), under_hatch = centre(hatch);
    under_tunnel.y = index.record(tunnel).max[1] - 1.0f;
    under_hatch.y = index.record(hatch).max[1] - 1.0f;
    ghosts.push_back(InterestGhost{0, under_tunnel, true});
    ghosts.push_back(InterestGhost{1, under_hatch, true});
    ghosts.push_back(InterestGhost{2, centre(report.interior_doors[1]), true});
    Interest streamed, grid(64);
    streamed.use_world(index, 1);
    streamed.rebuild(ghosts);
    grid.rebuild(ghosts);
    const auto has = [](const std::vector<std::uint32_t>& v, std::uint32_t slot) { return std::find(v.begin(), v.end(), slot) != v.end(); };
    std::vector<std::uint32_t> a, b;
    // the street right above the tunnel interior, 33 m over its ghost, radius 40: the grid sees it, the streamed world does not
    streamed.query(centre(report.interior_cells[1]), 40, a);
    grid.query(centre(report.interior_cells[1]), 40, b);
    std::printf("  above the tunnel interior: streamed %zu members, grid %zu\n", a.size(), b.size());
    check(has(b, 0) && !has(a, 0), "a street client's set leaves out the chunk under it");
    // lag compensation asks by place alone: there the streamed world answers as the grid does
    std::vector<std::uint32_t> area;
    streamed.query_area(centre(report.interior_cells[1]), 40, area);
    std::sort(area.begin(), area.end());
    std::sort(b.begin(), b.end());
    check(area == b, "a query by place finds the chunk under the street");
    a.clear();
    streamed.query(centre(report.interior_cells[0]), 40, a);
    check(has(a, 1), "the hatch interior behind a door in the square is in the set");
    a.clear();
    schema::Vec3 inside = centre(tunnel);
    inside.y = under_tunnel.y;
    streamed.query(inside, 200, a);
    check(has(a, 0) && has(a, 2) && !has(a, 1), "inside the tunnel interior: its ghost and the cell behind its door, not the hatch interior");
    // the cost of 10 000 queries at 40 m with doors on the world, against the same world's grid without graph chunks
    streaming::WorldIndex plain;
    {
        streaming::BuildResult r;
        std::vector<platform::FileInfo> dirs;
        const std::string chunks = platform::join(folder, "scenes/world/chunks");
        (void)platform::list_directory(chunks, dirs);
        for (const platform::FileInfo& d : dirs) if (d.name.starts_with("interior-")) (void)platform::remove_directory(platform::join(chunks, d.name));
        check(streaming::build_world_index(project, "world", {}, r, error) && streaming::WorldIndex::parse(r.bytes, plain, error), "the world without its interiors indexes");
    }
    Interest without;
    without.use_world(plain, 1);
    without.rebuild(ghosts);
    std::int64_t with_ns = 0, plain_ns = 0;
    std::vector<std::uint32_t> out;
    for (int round = 0; round < 10000; ++round) {
        const schema::Vec3 f = centre(static_cast<std::uint32_t>(round % 64));
        out.clear();
        std::int64_t t0 = platform::thread_cpu_ns();
        streamed.query(f, 40, out);
        with_ns += platform::thread_cpu_ns() - t0;
        out.clear();
        t0 = platform::thread_cpu_ns();
        without.query(f, 40, out);
        plain_ns += platform::thread_cpu_ns() - t0;
    }
    std::printf("  query at 40 m: %.0f ns with doors, %.0f ns without (thread CPU, 10 000 each, the clock pair included)\n", static_cast<double>(with_ns) / 1e4, static_cast<double>(plain_ns) / 1e4);
    (void)platform::remove_directory(folder);
}

// A start region reached by teleporters alone, no door in the world: a client standing in it sees the ghosts beside it.
JAGE_TEST(interest, a_client_in_a_start_region_reached_by_teleporters_sees_its_ghosts) {
    physics::link_physics_components();
    const jage::test::TempDir folder_tmp_3("interest-teleporters", false);
    const std::string& folder = folder_tmp_3.path();
    scene::WorldSpec spec;
    spec.count_x = spec.count_z = 4;
    spec.cell = 64;
    spec.entities = scene::Distribution{1, 1, 1, 1, 16};
    spec.colliders = scene::Distribution{1, 1, 1, 1, 16};
    spec.start_region = "start";
    spec.teleporters = 2;
    scene::WorldReport report;
    scene::Project project;
    streaming::BuildResult built;
    streaming::WorldIndex index;
    std::string error;
    check(scene::generate_synthetic_world(folder, spec, report, error) && project.open(folder, error) && streaming::build_world_index(project, "world", {}, built, error) &&
          streaming::WorldIndex::parse(built.bytes, index, error), "the world with a start region indexes");
    const std::uint32_t start = index.find("start");
    check(start != streaming::kNoChunk, "the start region is a graph chunk");
    if (start == streaming::kNoChunk) return;
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c)
        for (const streaming::Neighbour& n : index.explicit_neighbours(c)) check(n.kind != static_cast<std::uint16_t>(streaming::PortalKind::Door), "no door in the world");
    const streaming::ChunkRecord& r = index.record(start);
    const schema::Vec3 mid{0.5f * (r.min[0] + r.max[0]), 0.5f * (r.min[1] + r.max[1]), 0.5f * (r.min[2] + r.max[2])};
    std::vector<InterestGhost> ghosts;
    ghosts.push_back(InterestGhost{0, mid, true});
    ghosts.push_back(InterestGhost{1, schema::Vec3{mid.x + 5.0f, mid.y, mid.z}, true});
    Interest streamed;
    streamed.use_world(index, 1);
    streamed.rebuild(ghosts);
    std::vector<std::uint32_t> out;
    streamed.query(schema::Vec3{mid.x + 1.0f, mid.y, mid.z}, 40, out);
    std::sort(out.begin(), out.end());
    check(out == std::vector<std::uint32_t>{0, 1}, "both ghosts of the start region are in the set of a client standing in it");
    (void)platform::remove_directory(folder);
}

// A query whose cells saturate at both int32 ends: the span is counted in 64 bits, so it walks the ghosts instead of 2^64 cells.
JAGE_TEST(interest, a_query_whose_cell_range_saturates_at_both_ends_walks_the_ghosts) {
    std::vector<InterestGhost> ghosts(2);
    ghosts[0].slot = 0;
    ghosts[0].placed = true;
    ghosts[1].slot = 1;
    ghosts[1].placed = true;
    ghosts[1].position = {5.0f, 0.0f, 0.0f};
    Interest grid(1e-30f);
    grid.rebuild(ghosts);
    std::vector<std::uint32_t> out;
    grid.query(schema::Vec3{0.0f, 0.0f, 0.0f}, 1.0f, out);
    check(out.size() == 1 && out[0] == 0, "the ghost inside the radius and only it");
}
