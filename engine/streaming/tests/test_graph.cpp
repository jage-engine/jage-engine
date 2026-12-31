// The portal graph (manual 41, "Portals and graph chunks"): implicit terrain edges, doors and teleporters, the walk, the seam validator.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/streaming/soak.hpp"
#include "jage/streaming/space.hpp"
#include "jage/test/test.hpp"

namespace sc = jage::scene;
namespace st = jage::streaming;
namespace p = jage::platform;
namespace e = jage::ecs;

namespace {

struct Pool {
    explicit Pool(unsigned workers) { jage::jobs::start(workers); }
    ~Pool() { jage::jobs::stop(); }
};

// an n x n world of `cell` m cells, one boxed entity a chunk, with interiors and a start region
bool make(const std::string& folder, std::uint32_t n, std::uint32_t cell, std::uint32_t interiors, sc::WorldReport& report, std::uint32_t far = 0) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    (void)p::remove_directory(folder);
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = n;
    spec.cell = cell;
    spec.entities = sc::Distribution{1, 1, 1, 1, static_cast<std::uint64_t>(n) * n};
    spec.colliders = sc::Distribution{1, 1, 1, 1, static_cast<std::uint64_t>(n) * n};
    spec.far_reaching = far;
    spec.interiors = interiors;
    spec.interior_entities = 8;
    spec.start_region = "start";
    spec.teleporters = 2;
    std::string error;
    if (!sc::generate_synthetic_world(folder, spec, report, error)) { std::printf("world: %s\n", error.c_str()); return false; }
    return true;
}

bool index_of(const std::string& folder, st::BuildResult& r, st::WorldIndex& w) {
    sc::Project project;
    std::string error;
    if (!project.open(folder, error) || !st::build_world_index(project, "world", st::BuildOptions{}, r, error) || !st::WorldIndex::parse(r.bytes, w, error)) {
        std::printf("index: %s\n", error.c_str());
        return false;
    }
    return true;
}

std::size_t count_issues(const st::BuildResult& r, std::string_view text) {
    return static_cast<std::size_t>(std::count_if(r.issues.begin(), r.issues.end(), [&](const st::BuildIssue& i) { return i.error && i.text().find(text) != std::string::npos; }));
}

struct Driver {
    e::World world;
    st::Residency residency;
    sc::TransformSystem transforms;
    std::uint64_t tick = 0;
    void step() {
        (void)transforms.update(world);
        residency.update(world, tick);
        residency.commit(world, tick);
        ++tick;
    }
};

jage::schema::Vec3 centre_of(const st::WorldIndex& w, std::uint32_t c) {
    const st::ChunkRecord& r = w.record(c);
    if (w.is_graph(c)) return {0.5f * (r.min[0] + r.max[0]), 0.5f * (r.min[1] + r.max[1]), 0.5f * (r.min[2] + r.max[2])};
    const st::GridLookup& g = w.grid();
    return {static_cast<float>(g.origin_x + (r.x + 0.5) * g.cell), 0.0f, static_cast<float>(g.origin_z + (r.z + 0.5) * g.cell)};
}

}  // namespace

// The large-world grid: 1984 implicit terrain edges; with 33 interiors and a start region every chunk is in one component.
JAGE_TEST(graph, a_32_by_32_grid_has_1984_implicit_portals_in_one_component_with_its_interiors) {
    const jage::test::TempDir folder_tmp_1("streaming-graph-1984", false);
    const std::string& folder = folder_tmp_1.path();
    sc::WorldReport report;
    JAGE_CHECK(make(folder, 32, 512, 33, report));
    st::BuildResult r;
    st::WorldIndex w;
    JAGE_CHECK(index_of(folder, r, w));
    JAGE_CHECK(r.errors() == 0 && r.graph == 34 && w.chunk_count() == 1024 + 34 && w.kind() == st::IndexKind::Graph && w.version() == st::kIndexVersionFlippedMaterials && w.has_materials());
    std::uint32_t doors = 0, teleporters = 0;
    for (const st::PortalRecord& pr : w.portals()) (pr.kind == static_cast<std::uint16_t>(st::PortalKind::Door) ? doors : teleporters) += 1;
    JAGE_CHECK(w.terrain_edge_count() == 1984 && doors == 33 && teleporters == 3 && w.portal_count() == 1984 + 36);
    // one component over every portal, a teleporter taken both ways
    std::vector<std::vector<std::uint32_t>> links(w.chunk_count());
    for (std::uint32_t c = 0; c < w.chunk_count(); ++c)
        for (const st::Neighbour& n : w.neighbours(c)) { links[c].push_back(n.chunk); links[n.chunk].push_back(c); }
    std::vector<std::uint8_t> seen(w.chunk_count(), 0);
    std::vector<std::uint32_t> stack{0};
    seen[0] = 1;
    std::size_t reached = 0;
    while (!stack.empty()) {
        const std::uint32_t c = stack.back();
        stack.pop_back();
        ++reached;
        for (const std::uint32_t n : links[c]) if (seen[n] == 0) { seen[n] = 1; stack.push_back(n); }
    }
    std::printf("  %u chunks (%u graph), %u terrain edges, %u doors, %u teleporters, one component of %zu; index %zu bytes, %zu resident\n", w.chunk_count(), w.chunk_count() - w.grid_chunk_count(),
                w.terrain_edge_count(), doors, teleporters, reached, w.file_bytes(), w.resident_bytes());
    JAGE_CHECK(reached == w.chunk_count() && w.resident_bytes() <= 256u * 1024u);
    // a version 5 index keeps sections 1 to 4, 6 and 7 when section 5 joins it, and stays version 5
    std::vector<std::uint8_t> with;
    st::TargetPackages t;
    t.chunks.resize(w.chunk_count());
    std::string error;
    st::WorldIndex back;
    JAGE_CHECK(st::index_with_packages(r.bytes, std::span<const st::TargetPackages>(&t, 1), with, error) && st::WorldIndex::parse(with, back, error));
    JAGE_CHECK(back.version() == st::kIndexVersionFlippedMaterials && back.portal_count() == w.portal_count() && back.has_target(st::PackageTarget::Server) && back.has_materials());
    (void)p::remove_directory(folder);
}

// On open ground the walk is the Chebyshev ring over the covers, also for a source beyond the grid.
JAGE_TEST(graph, the_walk_over_the_grid_is_the_chebyshev_ring_over_the_covers) {
    const jage::test::TempDir folder_tmp_2("streaming-graph-ring", false);
    const std::string& folder = folder_tmp_2.path();
    sc::WorldReport report;
    jage::physics::link_physics_components();
    (void)p::remove_directory(folder);
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 8;
    spec.cell = 64;
    spec.entities = sc::Distribution{4, 12, 20, 20, 400};
    spec.colliders = sc::Distribution{2, 6, 10, 10, 200};
    spec.far_reaching = 6;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(folder, spec, report, error));
    st::BuildResult r;
    st::WorldIndex w;
    JAGE_CHECK(index_of(folder, r, w) && w.version() == st::kIndexVersionFlippedMaterials);
    st::WalkScratch scratch;
    std::vector<st::Reach> got;
    std::size_t compared = 0;
    for (std::int32_t z = -3; z < 11; ++z)
        for (std::int32_t x = -3; x < 11; ++x)
            for (std::int32_t radius = 0; radius <= 3; ++radius) {
                st::Place at;
                at.x = x;
                at.z = z;
                at.chunk = w.chunk_at(x, z);
                w.walk(at, radius, scratch, got);
                std::vector<st::Reach> want;
                for (std::uint32_t c = 0; c < w.chunk_count(); ++c) {
                    const st::CellRange cr = w.covered(c);
                    const std::int32_t d = std::max({cr.x0 - x, 0, x - cr.x1, cr.z0 - z, 0, z - cr.z1});
                    const std::int32_t own = std::max(std::abs(x - static_cast<std::int32_t>(w.record(c).x)), std::abs(z - static_cast<std::int32_t>(w.record(c).z)));
                    if (d <= radius) want.push_back(st::Reach{c, d, own});
                }
                bool same = want.size() == got.size();
                for (std::size_t i = 0; same && i < want.size(); ++i) same = want[i].chunk == got[i].chunk && want[i].hops == got[i].hops && want[i].own == got[i].own;
                JAGE_CHECK(same);
                ++compared;
            }
    std::printf("  %zu walks equal to the ring over the covers\n", compared);
    (void)p::remove_directory(folder);
}

// A chunk under a street is wanted by a street source only through its door: the tunnel interior, entered two cells away, is not
// activated from the street above it, and is from its door's cell; the hatch interior is activated from the cell above it.
JAGE_TEST(graph, a_chunk_under_a_street_is_activated_only_within_the_hop_radius) {
    const Pool pool(0);
    const jage::test::TempDir folder_tmp_3("streaming-graph-street", false);
    const std::string& folder = folder_tmp_3.path();
    sc::WorldReport report;
    JAGE_CHECK(make(folder, 8, 64, 2, report));
    sc::Project project;
    st::MemoryWorld mem;
    std::string error;
    JAGE_CHECK(project.open(folder, error) && st::bake_memory_world(project, "world", mem, error));
    const st::WorldIndex& w = mem.parsed;
    const std::uint32_t hatch = w.find("interior-000"), tunnel = w.find("interior-001");
    JAGE_CHECK(hatch != st::kNoChunk && tunnel != st::kNoChunk && report.interior_doors[0] == report.interior_cells[0] && report.interior_doors[1] != report.interior_cells[1]);
    const jage::schema::Vec3 above = centre_of(w, report.interior_cells[1]);
    // the street right above the tunnel interior: within a metre of its ceiling, three hops away
    const jage::schema::Vec3 below = centre_of(w, tunnel);
    const auto at = [&](const jage::schema::Vec3& v) { return w.locate(static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)); };
    JAGE_CHECK(at(above) == report.interior_cells[1] && at(below) == tunnel);
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 5;
    JAGE_CHECK(d.residency.attach(d.world, w, mem.reader(), profile, error));
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<sc::Transform>(source)->position = above;
    for (int i = 0; i < 30; ++i) d.step();
    const bool street = d.residency.activated(report.interior_cells[1]);
    const st::ChunkState under = d.residency.state(tunnel);
    std::printf("  street above the tunnel interior: its cell %s, the interior %s\n", street ? "activated" : "not activated", std::string(st::state_name(under)).c_str());
    JAGE_CHECK(street && under != st::ChunkState::Activated && under != st::ChunkState::Loaded && !d.residency.requested(tunnel));
    d.world.get<sc::Transform>(source)->position = centre_of(w, report.interior_doors[1]);
    for (int i = 0; i < 30; ++i) d.step();
    JAGE_CHECK(d.residency.activated(tunnel));
    d.world.get<sc::Transform>(source)->position = centre_of(w, report.interior_cells[0]);
    for (int i = 0; i < 30; ++i) d.step();
    JAGE_CHECK(d.residency.activated(hatch));
    // inside the interior the source keeps it and wants its door's cell
    d.world.get<sc::Transform>(source)->position = below;
    for (int i = 0; i < 60; ++i) d.step();
    JAGE_CHECK(d.residency.activated(tunnel) && d.residency.activated(report.interior_doors[1]));
    JAGE_CHECK(d.residency.health() == st::Health::Ok);
    (void)p::remove_directory(folder);
}

// A teleporter is a portal with a destination: walking to it requests the start region, and the body arrives in an activated chunk.
JAGE_TEST(graph, a_body_through_a_teleporter_finds_the_start_region_activated) {
    const Pool pool(0);
    const jage::test::TempDir folder_tmp_4("streaming-graph-teleporter", false);
    const std::string& folder = folder_tmp_4.path();
    sc::WorldReport report;
    JAGE_CHECK(make(folder, 8, 64, 2, report));
    sc::Project project;
    st::MemoryWorld mem;
    std::string error;
    JAGE_CHECK(project.open(folder, error) && st::bake_memory_world(project, "world", mem, error));
    const st::WorldIndex& w = mem.parsed;
    const std::uint32_t start = w.find("start");
    const st::PortalRecord* in = nullptr;
    const st::PortalRecord* out = nullptr;
    for (const st::PortalRecord& pr : w.portals()) {
        if (pr.kind != static_cast<std::uint16_t>(st::PortalKind::Teleporter)) continue;
        if (pr.to == start && in == nullptr) in = &pr;
        if (pr.from == start) out = &pr;
    }
    JAGE_CHECK(start != st::kNoChunk && in != nullptr && out != nullptr);
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 10;
    JAGE_CHECK(d.residency.attach(d.world, w, mem.reader(), profile, error));
    d.residency.keep_log(true);
    const e::Entity body = d.world.create<sc::Transform, st::StreamingSource>();
    // two cells west of the teleporter, walking east at 40 m/s
    double x = static_cast<double>(in->position[0]) - 128.0;
    const double z = static_cast<double>(in->position[2]);
    d.world.get<sc::Transform>(body)->position = {static_cast<float>(x), 0.0f, static_cast<float>(z)};
    for (int i = 0; i < 20; ++i) d.step();
    std::uint64_t entered = 0;
    while (x < static_cast<double>(in->position[0])) {
        x = std::min(x + 40.0 / 30.0, static_cast<double>(in->position[0]));
        d.world.get<sc::Transform>(body)->position = {static_cast<float>(x), 0.0f, static_cast<float>(z)};
        if (entered == 0 && w.locate(x, 0.0, z) == in->from) entered = d.tick;
        d.step();
    }
    const bool ready = d.residency.activated(start);
    std::uint64_t requested = 0;
    for (const st::TransitionRecord& rec : d.residency.log()) if (rec.chunk == start && rec.transition == st::Transition::Request) requested = rec.tick;
    std::printf("  entered the teleporter's cell at tick %llu, start region requested at %llu, at the teleporter (tick %llu) %s\n", static_cast<unsigned long long>(entered),
                static_cast<unsigned long long>(requested), static_cast<unsigned long long>(d.tick), ready ? "activated" : "not activated");
    JAGE_CHECK(ready && requested != 0 && requested <= entered);
    // through it: the body stands in the start region, which stays; walking to its way out requests the exit cell
    d.world.get<sc::Transform>(body)->position = {in->destination[0], in->destination[1], in->destination[2]};
    d.step();
    JAGE_CHECK(d.residency.activated(start) && w.locate(static_cast<double>(in->destination[0]), static_cast<double>(in->destination[1]), static_cast<double>(in->destination[2])) == start);
    for (int i = 0; i < 20; ++i) d.step();
    JAGE_CHECK(d.residency.activated(out->to));
    (void)p::remove_directory(folder);
}

// The seam validator: a door one side declares, two sides that disagree and a teleporter that lands outside its chunk are errors
// naming both chunks; overlapping graph chunks and a graph chunk without bounds are errors too.
JAGE_TEST(graph, a_portal_whose_sides_do_not_agree_is_an_error_naming_both_chunks) {
    const jage::test::TempDir folder_tmp_5("streaming-graph-seams", false);
    const std::string& folder = folder_tmp_5.path();
    sc::WorldReport report;
    JAGE_CHECK(make(folder, 4, 64, 2, report));
    st::BuildResult r;
    st::WorldIndex w;
    JAGE_CHECK(index_of(folder, r, w) && r.errors() == 0);
    const auto dir = [&](std::string_view name) { return p::join(p::join(folder, "scenes/world/chunks"), std::string(name)); };
    const std::string cell0 = w.name(report.interior_doors[0]).data();
    sc::Document a, b;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(a.load(dir("interior-000"), issues) && b.load(dir(cell0), issues));
    // the interior's side moved by a centimetre
    std::vector<sc::ChunkPortal> moved = a.portals();
    moved[0].position[0] += 0.01;
    a.set_portals(moved);
    JAGE_CHECK(a.save(a.directory(), issues));
    JAGE_CHECK(index_of(folder, r, w) && count_issues(r, "the two sides of the door between chunks " + std::string(cell0) + " and interior-000 do not agree") == 1);
    // the cell's side gone
    std::vector<sc::ChunkPortal> kept;
    for (const sc::ChunkPortal& pr : b.portals()) if (pr.to != "interior-000") kept.push_back(pr);
    b.set_portals(kept);
    JAGE_CHECK(b.save(b.directory(), issues));
    JAGE_CHECK(index_of(folder, r, w) && count_issues(r, "the door from chunk " + std::string(cell0) + " to interior-000 has no side") + count_issues(r, "the door from chunk interior-000 to " + std::string(cell0) + " has no side") == 1);
    // a teleporter landing outside the start region, and one to a chunk that does not exist
    sc::Document t;
    const std::string tcell = w.name(report.teleporter_cells[0]).data();
    JAGE_CHECK(t.load(dir(tcell), issues));
    std::vector<sc::ChunkPortal> tp = t.portals();
    tp[0].destination[1] = 0.0;
    sc::ChunkPortal nowhere = tp[0];
    nowhere.to = "nowhere";
    tp.push_back(nowhere);
    t.set_portals(tp);
    JAGE_CHECK(t.save(t.directory(), issues));
    JAGE_CHECK(index_of(folder, r, w) && count_issues(r, "the teleporter from chunk " + tcell + " to start lands outside chunk start") == 1 && count_issues(r, "to nowhere, which is no other chunk") == 1);
    // a graph chunk over another's space, and one without bounds
    sc::Document over;
    over.set_kind(sc::DocumentKind::Chunk);
    over.set_name("world/over");
    sc::ChunkBounds bounds;
    bounds.set = true;
    const st::ChunkRecord& start = w.record(w.find("start"));
    for (int i = 0; i < 3; ++i) { bounds.min[i] = static_cast<double>(start.min[i]) + 1.0; bounds.max[i] = static_cast<double>(start.max[i]) - 1.0; }
    over.set_bounds(bounds);
    JAGE_CHECK(over.save(dir("over"), issues));
    sc::Document loose;
    loose.set_kind(sc::DocumentKind::Chunk);
    loose.set_name("world/loose");
    JAGE_CHECK(loose.save(dir("loose"), issues));
    JAGE_CHECK(index_of(folder, r, w) && count_issues(r, "the bounds of graph chunks over and start overlap") == 1 && count_issues(r, "world/loose: error") == 1 && w.find("loose") == st::kNoChunk);
    (void)p::remove_directory(folder);
}

// The soak over a graph world, unpaced (late reads wait and change nothing): the same sequence on one, four and every worker and with
// slow reads; every teleporter arrival finds its chunk activated.
JAGE_TEST(graph, a_graph_soak_is_deterministic_and_its_teleporter_arrivals_find_their_chunk_activated) {
    const jage::test::TempDir folder_tmp_6("streaming-graph-soak", false);
    const std::string& folder = folder_tmp_6.path();
    sc::WorldReport report;
    JAGE_CHECK(make(folder, 8, 128, 6, report));
    sc::Project project;
    st::MemoryWorld mem;
    std::string error;
    JAGE_CHECK(project.open(folder, error) && st::bake_memory_world(project, "world", mem, error));
    st::SoakResult runs[4];
    const unsigned workers[4] = {1, 4, 0, 0};
    for (int i = 0; i < 4; ++i) {
        const Pool pool(workers[i]);
        st::SoakOptions o;
        o.sources = 12;
        o.moving = true;
        o.ticks = 3000;
        o.paced = false;
        o.teleport_ticks = 300;
        o.profile.lead_ticks = 10;
        o.source.linger_s = 2;
        o.read_delay_ns = i == 3 ? 2'000'000 : 0;
        JAGE_CHECK(st::run_soak(mem.parsed, mem.reader(), o, runs[i], error));
    }
    const st::SoakResult& a = runs[0];
    std::printf("  %llu transitions, %llu teleports into graph chunks, %llu teleporter arrivals (%llu found activated, %llu waited), stream-late %llu / %llu with slow reads\n",
                static_cast<unsigned long long>(a.counters.transitions), static_cast<unsigned long long>(a.interior_visits), static_cast<unsigned long long>(a.portal_arrivals),
                static_cast<unsigned long long>(a.portal_arrivals_active), static_cast<unsigned long long>(a.portal_arrivals_held), static_cast<unsigned long long>(a.counters.late),
                static_cast<unsigned long long>(runs[3].counters.late));
    for (int i = 1; i < 4; ++i) JAGE_CHECK(runs[i].sequence == a.sequence && runs[i].world_hash == a.world_hash);
    JAGE_CHECK(a.interior_visits > 0 && a.portal_arrivals > 0 && a.portal_arrivals_active == a.portal_arrivals && a.health == st::Health::Ok);
    (void)p::remove_directory(folder);
}

namespace {

// A version 1 index written by hand: an n x n grid of 64 m cells whose every record covers the whole grid.
std::vector<std::uint8_t> covering_everything(std::uint32_t n) {
    const std::uint32_t count = n * n;
    std::vector<st::ChunkRecord> records(count);
    std::string names;
    std::vector<std::uint32_t> table;
    for (std::uint32_t c = 0; c < count; ++c) {
        char name[16];
        std::snprintf(name, sizeof name, "c%07u", c);
        records[c].name = static_cast<std::uint32_t>(names.size());
        records[c].x = static_cast<std::uint16_t>(c % n);
        records[c].z = static_cast<std::uint16_t>(c / n);
        records[c].layers = 1;
        records[c].cover[2] = records[c].cover[3] = static_cast<std::uint16_t>(n - 1);
        table.push_back(records[c].name);
        table.push_back(c);
        names += name;
        names.push_back('\0');
    }
    std::vector<std::uint8_t> b(st::kHeaderBytes + 4 * st::kSectionEntryBytes, 0);
    const auto put = [&](std::size_t at, const void* v, std::size_t bytes) { std::memcpy(b.data() + at, v, bytes); };
    const auto section = [&](std::uint32_t id, std::uint32_t items, const void* data, std::size_t bytes) {
        while (b.size() % 8 != 0) b.push_back(0);
        const std::uint32_t entry[4] = {id, items, static_cast<std::uint32_t>(b.size()), static_cast<std::uint32_t>(bytes)};
        put(st::kHeaderBytes + (id - 1) * st::kSectionEntryBytes, entry, sizeof entry);
        const auto* p8 = static_cast<const std::uint8_t*>(data);
        b.insert(b.end(), p8, p8 + bytes);
    };
    put(0, st::kIndexMagic, 8);
    const std::uint32_t head[6] = {1, 0, count, 4, n, n};
    put(8, head, sizeof head);
    const double grid[3] = {0, 0, 64};
    put(32, grid, sizeof grid);
    const std::uint32_t tail[2] = {1, count};
    put(56, tail, sizeof tail);
    section(1, count, records.data(), records.size() * sizeof(st::ChunkRecord));
    const std::vector<std::uint32_t> offsets(count + 1, 0);
    section(2, 0, offsets.data(), offsets.size() * 4);
    std::vector<std::uint8_t> nam(table.size() * 4);
    std::memcpy(nam.data(), table.data(), nam.size());
    nam.insert(nam.end(), names.begin(), names.end());
    section(3, count, nam.data(), nam.size());
    const char strings[] = "{x:03}_{z:03}\0base";
    section(4, 2, strings, sizeof strings);
    while (b.size() % 8 != 0) b.push_back(0);
    const jage::core::Sha256 footer = jage::core::sha256(b);
    b.insert(b.end(), footer.bytes.begin(), footer.bytes.end());
    return b;
}

}  // namespace

// Covers that name more cells than kMaxCellEntries are refused before a list is sized (a 32-bit count of them wrapped and the
// placing pass wrote past the list); a graph chunk whose bounds reach past the grid's edge is found there.
JAGE_TEST(graph, covers_past_the_entry_limit_are_refused_and_a_graph_chunk_over_the_grid_edge_is_found_beyond_it) {
    st::WorldIndex w;
    std::string error;
    JAGE_CHECK(st::WorldIndex::parse(covering_everything(8), w, error));
    JAGE_CHECK(!st::WorldIndex::parse(covering_everything(72), w, error) && error.find("at most 16777216") != std::string::npos);
    const jage::test::TempDir folder_tmp_7("streaming-graph-edge", false);
    const std::string& folder = folder_tmp_7.path();
    sc::WorldReport report;
    st::BuildResult r;
    JAGE_CHECK(make(folder, 4, 64, 0, report) && index_of(folder, r, w));
    const std::uint32_t start = w.find("start");
    JAGE_CHECK(start != st::kNoChunk);
    if (start == st::kNoChunk) return;
    std::uint32_t at = 0;
    for (std::uint32_t s = 0; s < 4; ++s) {
        std::uint32_t entry[4];
        std::memcpy(entry, r.bytes.data() + st::kHeaderBytes + s * st::kSectionEntryBytes, sizeof entry);
        if (entry[0] == 1) at = entry[2];
    }
    // the start region's bounds pulled 20 m past the grid's -x edge
    const st::ChunkRecord rec = w.record(start);
    const float min_x = static_cast<float>(w.grid().origin_x - 20.0);
    std::memcpy(r.bytes.data() + at + static_cast<std::size_t>(start) * sizeof(st::ChunkRecord) + 16, &min_x, 4);
    const std::size_t body = r.bytes.size() - 32;
    const jage::core::Sha256 footer = jage::core::sha256(std::span<const std::uint8_t>(r.bytes.data(), body));
    std::memcpy(r.bytes.data() + body, footer.bytes.data(), 32);
    JAGE_CHECK(st::WorldIndex::parse(r.bytes, w, error));
    const double y = 0.5 * (static_cast<double>(rec.min[1]) + static_cast<double>(rec.max[1])), z = 0.5 * (static_cast<double>(rec.min[2]) + static_cast<double>(rec.max[2]));
    JAGE_CHECK(w.locate(w.grid().origin_x - 10.0, y, z) == start && w.place_of(w.grid().origin_x - 10.0, y, z).chunk == start);
    (void)p::remove_directory(folder);
}

// A grid origin or a cell size whose inverse is not finite, and a chunk name holding '@', are refused at parse.
JAGE_TEST(graph, an_index_with_a_grid_that_is_not_finite_or_a_name_with_an_at_sign_is_refused) {
    st::WorldIndex w;
    std::string error;
    const auto refused = [&](std::vector<std::uint8_t> b, std::size_t at, double value, const char* expect) {
        std::memcpy(b.data() + at, &value, 8);
        const jage::core::Sha256 footer = jage::core::sha256(std::span<const std::uint8_t>(b.data(), b.size() - 32));
        std::memcpy(b.data() + b.size() - 32, footer.bytes.data(), 32);
        return !st::WorldIndex::parse(b, w, error) && error.find(expect) != std::string::npos;
    };
    const std::vector<std::uint8_t> good = covering_everything(4);
    JAGE_CHECK(st::WorldIndex::parse(good, w, error));
    JAGE_CHECK(refused(good, 32, std::numeric_limits<double>::quiet_NaN(), "not a finite number"));
    JAGE_CHECK(refused(good, 40, std::numeric_limits<double>::infinity(), "not a finite number"));
    JAGE_CHECK(refused(good, 48, 1e-310, "not a finite number"));
    std::vector<std::uint8_t> at_sign = good;
    const auto name = std::search(at_sign.begin(), at_sign.end(), std::begin("c0000003"), std::end("c0000003") - 1);
    JAGE_CHECK(name != at_sign.end());
    if (name == at_sign.end()) return;
    *(name + 1) = '@';
    const std::size_t body = at_sign.size() - 32;
    const jage::core::Sha256 footer = jage::core::sha256(std::span<const std::uint8_t>(at_sign.data(), body));
    std::memcpy(at_sign.data() + body, footer.bytes.data(), 32);
    JAGE_CHECK(!st::WorldIndex::parse(at_sign, w, error) && error.find("holds '@'") != std::string::npos);
}

namespace {
// An object at a place in a chunk directory, which is made when it is not there; `layer`: of a layer directory.
bool place_in(const std::string& folder, const std::string& directory, std::string_view name, const double at[3], std::string_view layer = {}) {
    const std::string dir = p::join(p::join(folder, "scenes/world/chunks"), directory);
    sc::Document doc;
    std::vector<sc::Issue> issues;
    if (p::exists(dir)) { if (!doc.load(dir, issues)) return false; }
    else { doc.set_kind(sc::DocumentKind::Chunk); doc.set_name("world/" + directory); doc.set_layer(layer); }
    namespace js = jage::core::json;
    sc::Entity& thing = doc.create(name, {});
    thing.components["Transform"] = js::Value(js::Object{{"position", js::Value(js::Array{js::Value(at[0]), js::Value(at[1]), js::Value(at[2])})}});
    return doc.save(dir, issues, false);
}
std::vector<std::string> outside_of(const st::BuildResult& r) {
    std::vector<std::string> out;
    for (const st::BuildIssue& i : r.issues) if (!i.error && i.issue.field == "bounds") out.push_back(i.chunk + ": " + i.issue.message);
    return out;
}
}  // namespace

// Bug: only the chunk's own directory was measured against its box, never a layer's, and the warning named no object and no number.
JAGE_TEST(graph, objects_outside_a_graph_chunks_box_are_named_with_their_numbers_in_every_layer_directory) {
    const jage::test::TempDir tmp("streaming-graph-outside", false);
    const std::string& folder = tmp.path();
    sc::WorldReport report;
    JAGE_CHECK(make(folder, 4, 64, 1, report));
    st::BuildResult r;
    st::WorldIndex w;
    JAGE_CHECK(index_of(folder, r, w) && r.errors() == 0 && outside_of(r).empty());
    const std::uint32_t chunk = w.find("interior-000");
    JAGE_CHECK(chunk != st::kNoChunk);
    if (chunk == st::kNoChunk) return;
    const st::ChunkRecord box = w.record(chunk);
    sc::Document world;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(world.load(p::join(folder, "scenes/world"), issues));
    world.set_layers({"base", "blockout"});
    JAGE_CHECK(world.save(world.directory(), issues));
    const double low[3] = {static_cast<double>(box.min[0]) + 2, static_cast<double>(box.min[1]) - 5.75, static_cast<double>(box.min[2]) + 2};
    const double inside[3] = {low[0], static_cast<double>(box.min[1]) + 1, low[2]};
    JAGE_CHECK(place_in(folder, "interior-000@blockout", "Work floor", low, "blockout") && place_in(folder, "interior-000@blockout", "Bench", inside, "blockout"));
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    st::BuildOptions kept;
    kept.state = p::join(folder, "state.bin");
    for (int round = 0; round < 2; ++round) {  // the second one takes every directory from the state
        JAGE_CHECK(st::build_world_index(project, "world", kept, r, error) && r.errors() == 0);
        const std::vector<std::string> lines = outside_of(r);
        for (const std::string& l : lines) std::printf("  %s\n", l.c_str());
        JAGE_CHECK(lines.size() == 1 && lines[0].starts_with("world/interior-000@blockout: ") && lines[0].contains("\"Work floor\" at y ") && lines[0].contains(", 5.75 m before its box begins at ") && !lines[0].contains("Bench"));
    }
    JAGE_CHECK(r.parsed == 0 && r.reused != 0);
    // the pack of a client, which an editor's open and a Play make first, hands the lines on
    st::PackResult packed;
    JAGE_CHECK(st::pack_world(project, "world", st::PackageTarget::Client, 2, packed, error) && packed.outside.size() == 1 && packed.outside[0].starts_with("world/interior-000@blockout: "));
}

// What an object adds to a box: its own mesh, a hull far larger than the box only its position, and one far away nothing.
JAGE_TEST(graph, a_box_takes_an_objects_mesh_unless_it_is_far_larger_than_the_box) {
    const double min[3] = {0, 0, 0}, max[3] = {96, 40, 96};
    const auto thing = [](const char* name, double x, double y, double z, double half) {
        st::Extent e;
        e.name = name;
        const double at[3] = {x, y, z};
        e.mesh = half > 0;
        for (int a = 0; a < 3; ++a) { e.at[a] = at[a]; e.min[a] = at[a] - half; e.max[a] = at[a] + half; }
        return e;
    };
    const std::vector<st::Extent> all{thing("table", 40, 1, 40, 2), thing("hull", 48, 20, 48, 140), thing("light", 10, 45, 10, 0), thing("lost", 700, 0, 0, 1)};
    const st::SpaceFit fit = st::space_fit(all, min, max);
    JAGE_CHECK(fit.held.any && fit.held.min[1] == -1 && fit.held.low[1] == "table" && fit.held.max[1] == 45 && fit.held.high[1] == "light" && fit.held.min[0] == 10 && fit.held.max[0] == 48);
    JAGE_CHECK(fit.hulls == std::vector<std::size_t>{1} && fit.away == std::vector<std::size_t>{3});
    JAGE_CHECK(st::outside_text(st::reach_of(std::span(all).first(2)), min, max).empty());
    JAGE_CHECK(st::outside_text(st::reach_of(all), min, max).contains("\"light\" at y 45.00, 5.00 m past its box's end at 40.00"));
}

// A graph chunk's space changes under a running residency: a source that stood beside the old one is in the new one without moving; and a
// kept unit is loaded and stays wherever the sources are.
JAGE_TEST(graph, a_grown_box_loads_its_chunk_for_a_source_that_stands_still_and_kept_units_stay) {
    const Pool pool(0);
    const jage::test::TempDir tmp("streaming-graph-space", false);
    const std::string& folder = tmp.path();
    sc::WorldReport report;
    JAGE_CHECK(make(folder, 8, 64, 2, report));
    sc::Project project;
    st::MemoryWorld mem;
    std::string error;
    JAGE_CHECK(project.open(folder, error) && st::bake_memory_world(project, "world", mem, error));
    st::WorldIndex& w = mem.parsed;
    const std::uint32_t tunnel = w.find("interior-001"), hatch = w.find("interior-000");
    JAGE_CHECK(tunnel != st::kNoChunk && hatch != st::kNoChunk);
    if (tunnel == st::kNoChunk || hatch == st::kNoChunk) return;
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 5;
    JAGE_CHECK(d.residency.attach(d.world, w, mem.reader(), profile, error));
    const st::ChunkRecord old = w.record(tunnel);
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<st::StreamingSource>(source)->activate_radius = 0;
    d.world.get<st::StreamingSource>(source)->load_radius = 0;
    d.world.get<st::StreamingSource>(source)->linger_s = 0;
    const jage::schema::Vec3 middle = centre_of(w, tunnel);
    d.world.get<sc::Transform>(source)->position = {middle.x, old.min[1] - 6.0f, middle.z};
    for (int i = 0; i < 40; ++i) d.step();
    JAGE_CHECK(!d.residency.activated(tunnel));
    double min[3], max[3];
    for (int a = 0; a < 3; ++a) { min[a] = static_cast<double>(old.min[a]); max[a] = static_cast<double>(old.max[a]); }
    min[1] -= 8;
    JAGE_CHECK(w.set_space(tunnel, min, max, error) && w.locate(static_cast<double>(middle.x), min[1] + 2, static_cast<double>(middle.z)) == tunnel);
    d.residency.places_changed();
    for (int i = 0; i < 40; ++i) d.step();
    JAGE_CHECK(d.residency.activated(tunnel));
    // back: the index answers as before the change
    for (int a = 0; a < 3; ++a) { min[a] = static_cast<double>(old.min[a]); max[a] = static_cast<double>(old.max[a]); }
    JAGE_CHECK(w.set_space(tunnel, min, max, error) && std::memcmp(&w.record(tunnel), &old, sizeof old) == 0);
    JAGE_CHECK(!w.set_space(report.interior_cells[0], min, max, error));
    d.residency.places_changed();
    for (int i = 0; i < 80; ++i) d.step();
    JAGE_CHECK(!d.residency.activated(tunnel));
    const std::uint32_t units[1] = {hatch};
    d.residency.keep_units(units);
    for (int i = 0; i < 40; ++i) d.step();
    JAGE_CHECK(d.residency.activated(hatch) && d.residency.stored_bytes(hatch) != 0);
    d.residency.keep_units({});
    for (int i = 0; i < 80; ++i) d.step();
    JAGE_CHECK(!d.residency.activated(hatch) && d.residency.health() == st::Health::Ok);
}
