// Residency (manual 41, "Residency"): rings, hysteresis, linger, the deterministic queue, the lead, block-if-late, budgets, failures.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "jage/core/geo.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/residency.hpp"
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
namespace e = jage::ecs;

namespace {

constexpr double kCell = 64;

// an 8 x 8 world of 64 m cells with a 9 x 9 terrain each; with `stateful` its densest chunk gets a kinematic RigidBody on every entity
struct TestWorld {
    std::optional<jage::test::TempDir> folder_owner;
    std::string folder;
    sc::Project project;
    st::MemoryWorld world;
    std::uint32_t stateful = st::kNoChunk;
    std::int32_t sx = 0, sz = 0;  // that chunk's cell
};

bool make_world(const std::string& tag, TestWorld& t, bool with_rows, std::uint32_t far_reaching = 0) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    t.folder_owner.emplace(tag, false);
    t.folder = t.folder_owner->path();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 8;
    spec.cell = static_cast<std::uint32_t>(kCell);
    spec.entities = sc::Distribution{4, 12, 20, 20, 400};
    spec.colliders = sc::Distribution{2, 6, 10, 10, 200};
    spec.terrain = 9;
    spec.far_reaching = far_reaching;
    sc::WorldReport report;
    std::string error;
    if (!sc::generate_synthetic_world(t.folder, spec, report, error) || !t.project.open(t.folder, error) || !st::bake_memory_world(t.project, "world", t.world, error)) {
        std::printf("test world: %s\n", error.c_str());
        return false;
    }
    if (!with_rows) return true;
    const std::uint32_t stateful = static_cast<std::uint32_t>(std::max_element(report.entities.begin(), report.entities.end()) - report.entities.begin());
    t.stateful = stateful;
    const jage::schema::Type* body = jage::schema::find_type("RigidBody");
    const st::GridLookup& g = t.world.parsed.grid();
    sc::WorldGrid grid;
    grid.cell = g.cell;
    grid.count_x = static_cast<std::uint32_t>(g.nx);
    grid.count_z = static_cast<std::uint32_t>(g.nz);
    const std::uint32_t x = stateful % grid.count_x, z = stateful / grid.count_x;
    const std::string dir = scene_dir(t.project, "world/" + grid.key_of(x, z));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    if (body == nullptr || !doc.load(dir, issues)) return false;
    for (const sc::LocalId id : doc.all()) {
        auto& rb = doc.find(id)->components["RigidBody"];
        rb = jage::schema::to_json(*body, body->defaults);
        rb.set("motion", jage::core::json::Value(std::string("Kinematic")));
    }
    st::PackageStats stats;
    if (!st::bake_server_package(doc, dir, grid, x, z, t.world.packages[stateful], stats, issues) || !st::reindex_memory_world(t.world, error)) return false;
    t.sx = static_cast<std::int32_t>(x);
    t.sz = static_cast<std::int32_t>(z);
    return stats.rows > 3;
}

jage::schema::Vec3 centre(std::int32_t x, std::int32_t z) { return {static_cast<float>((x + 0.5) * kCell), 0.0f, static_cast<float>((z + 0.5) * kCell)}; }

std::int32_t ring(std::int32_t x, std::int32_t z, const st::CellRange& r) { return std::max({r.x0 - x, 0, x - r.x1, r.z0 - z, 0, z - r.z1}); }
std::int32_t own(std::int32_t x, std::int32_t z, const st::ChunkRecord& r) { return std::max(std::abs(x - static_cast<std::int32_t>(r.x)), std::abs(z - static_cast<std::int32_t>(r.z))); }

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
    std::vector<st::TransitionRecord> of(std::uint32_t chunk) const {
        std::vector<st::TransitionRecord> out;
        for (const st::TransitionRecord& r : residency.log()) if (r.chunk == chunk) out.push_back(r);
        return out;
    }
};

bool has(const std::vector<st::TransitionRecord>& log, st::Transition t, std::uint64_t tick) {
    return std::any_of(log.begin(), log.end(), [&](const st::TransitionRecord& r) { return r.transition == t && r.tick == tick; });
}

struct Pool {
    explicit Pool(unsigned workers) { jage::jobs::start(workers); }
    ~Pool() { jage::jobs::stop(); }
};

}  // namespace

JAGE_TEST(residency, a_source_activates_its_ring_after_the_lead_in_queue_order_holds_it_inside_the_margin_and_lets_it_go_after_the_linger) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-rings", t, true));
    const std::uint32_t c = t.stateful;
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 5;
    std::string error;
    d.residency.keep_log(true);
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), profile, error));
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<st::StreamingSource>(source)->linger_s = 0.5f;  // 15 ticks
    d.world.get<sc::Transform>(source)->position = centre(t.sx, t.sz);
    const st::WorldIndex& index = t.world.parsed;
    std::vector<std::uint32_t> ring1;
    for (std::uint32_t k = 0; k < index.chunk_count(); ++k) if (ring(t.sx, t.sz, index.covered(k)) <= 1) ring1.push_back(k);
    std::sort(ring1.begin(), ring1.end(), [&](std::uint32_t a, std::uint32_t b) {
        const std::int32_t da = own(t.sx, t.sz, index.record(a)), db = own(t.sx, t.sz, index.record(b));
        return da != db ? da < db : a < b;
    });
    JAGE_CHECK(ring1.size() >= 4 && ring1.front() == c);
    for (std::size_t i = 0; i < 6 + ring1.size(); ++i) d.step();
    // requested at tick 0, then one a tick from L on: the chunk under the source first, then by distance and index
    for (std::size_t k = 0; k < ring1.size(); ++k) JAGE_CHECK(has(d.of(ring1[k]), st::Transition::Request, 0) && has(d.of(ring1[k]), st::Transition::Activate, 5 + k));
    // every row of the chunk is owned by it, its static block resident
    const std::vector<e::Entity> rows(d.residency.rows(c).begin(), d.residency.rows(c).end());
    std::size_t live = 0;
    for (const e::Entity r : rows) {
        if (!d.world.alive(r)) continue;
        ++live;
        JAGE_CHECK(d.world.get_read<sc::SceneOwner>(r) != nullptr && d.world.get_read<sc::SceneOwner>(r)->scene == sc::chunk_owner(c));
    }
    JAGE_CHECK(live > 3 && jage::physics::static_block_resident(d.world, c));
    // the cells two, three and four rings away from the chunk's cover, along x
    std::int32_t held = 0, gone = 0, far = 0;
    const st::CellRange cover = index.covered(c);
    for (std::int32_t x = cover.x1 + 1; x < cover.x1 + 12; ++x) {
        const std::int32_t r = ring(x, cover.z0, cover);
        if (r == 2 && held == 0) held = x;
        if (r == 3 && gone == 0) gone = x;
        if (r == 4 && far == 0) far = x;
    }
    // inside the margin the chunk stays activated with no transition of its own
    const std::size_t own_before = d.of(c).size();
    d.world.get<sc::Transform>(source)->position = centre(held, cover.z0);
    d.step();
    JAGE_CHECK(d.residency.activated(c) && d.of(c).size() == own_before);
    // beyond it the linger starts; 15 ticks later the chunk deactivates within the destroy budget and stays Loaded in the load margin
    d.world.get<sc::Transform>(source)->position = centre(gone, cover.z0);
    const std::uint64_t left = d.tick;
    for (int i = 0; i < 40; ++i) d.step();
    JAGE_CHECK(has(d.of(c), st::Transition::Linger, left));
    std::uint64_t ended = 0, lingered = 0;
    for (const st::TransitionRecord& r : d.residency.log()) lingered += r.transition == st::Transition::Linger && r.tick + 1 >= left && r.tick <= left ? 1u : 0u;
    for (const st::TransitionRecord& r : d.of(c)) if (r.transition == st::Transition::Deactivated) ended = r.tick;
    // one chunk deactivates a tick, those that lingered first or have a lower index before it
    JAGE_CHECK(ended >= left + 15 && ended < left + 15 + lingered && has(d.of(c), st::Transition::Deactivate, ended));
    JAGE_CHECK(d.residency.state(c) == st::ChunkState::Loaded && !jage::physics::static_block_resident(d.world, c));
    for (const e::Entity r : rows) JAGE_CHECK(!d.world.alive(r));
    // back on its cell: a new request, activated L later from the block physics handed back
    d.world.get<sc::Transform>(source)->position = centre(t.sx, t.sz);
    const std::uint64_t back = d.tick;
    for (int i = 0; i < 6; ++i) d.step();
    JAGE_CHECK(has(d.of(c), st::Transition::Request, back) && has(d.of(c), st::Transition::Activate, back + 5) && jage::physics::static_block_resident(d.world, c));
    // far away: linger, deactivation and the unload in the tick the deactivation ends
    d.world.get<sc::Transform>(source)->position = centre(far, cover.z0);
    const std::uint64_t away = d.tick;
    for (int i = 0; i < 40; ++i) d.step();
    std::uint64_t out = 0;
    for (const st::TransitionRecord& r : d.of(c)) if (r.transition == st::Transition::Deactivated && r.tick >= away) out = r.tick;
    JAGE_CHECK(has(d.of(c), st::Transition::Linger, away) && out >= away + 15 && has(d.of(c), st::Transition::Unload, out) && d.residency.state(c) == st::ChunkState::Unloaded);
    JAGE_CHECK(d.residency.health() == st::Health::Ok);
    (void)p::remove_directory(t.folder);
}

// Bug: a SceneOrigin without a frame let attach take the origin of the moment as the frame of every block it decodes.
JAGE_TEST(residency, attach_refuses_a_scene_origin_without_an_authored_frame) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-frame", t, false));
    std::string error;
    {
        Driver d;
        const e::Entity origin = d.world.create<sc::SceneOrigin>();
        d.world.get<sc::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
        JAGE_CHECK(!d.residency.attach(d.world, t.world.parsed, t.world.reader(), st::ResidencyProfile{}, error) && error.find("authored frame") != std::string::npos);
    }
    Driver d;
    const e::Entity origin = d.world.create<sc::SceneOrigin>();
    d.world.get<sc::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    d.world.get<sc::SceneOrigin>(origin)->frame_ecef = {6378137.0, 0, 0};
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), st::ResidencyProfile{}, error));
    (void)p::remove_directory(t.folder);
}

JAGE_TEST(residency, deactivation_spends_the_destroy_budget_a_tick) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-budget", t, true));
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 1;
    profile.destroys_per_tick = 3;
    std::string error;
    d.residency.keep_log(true);
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), profile, error));
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<st::StreamingSource>(source)->linger_s = 0;
    d.world.get<sc::Transform>(source)->position = centre(t.sx, t.sz);
    for (int i = 0; i < 12; ++i) d.step();
    const std::size_t rows = d.residency.rows(t.stateful).size();
    JAGE_CHECK(d.residency.activated(t.stateful) && rows > 3);
    d.world.get<sc::Transform>(source)->position = centre(t.sx + 20, t.sz + 20);
    const std::uint64_t left = d.tick;
    for (int i = 0; i < 40; ++i) d.step();
    const auto log = d.of(t.stateful);
    std::uint64_t began = 0, ended = 0;
    for (const st::TransitionRecord& r : log) {
        if (r.transition == st::Transition::Deactivate) began = r.tick;
        if (r.transition == st::Transition::Deactivated) ended = r.tick;
    }
    JAGE_CHECK(began >= left && ended == began + (rows + 2) / 3 - 1 && d.residency.counters().destroyed >= rows);
    (void)p::remove_directory(t.folder);
}

JAGE_TEST(residency, a_teleport_activates_its_chunk_exactly_the_lead_after_it) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-teleport", t, false));
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 30;
    std::string error;
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), profile, error));
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<sc::Transform>(source)->position = centre(0, 0);
    for (int i = 0; i < 60; ++i) d.step();
    const std::uint32_t target = t.world.parsed.cell_of((7 + 0.5) * kCell, (7 + 0.5) * kCell);
    JAGE_CHECK(!d.residency.activated(target));
    d.world.get<sc::Transform>(source)->position = centre(7, 7);
    const std::uint64_t at = d.tick;
    while (d.tick < at + 30) { d.step(); JAGE_CHECK(!d.residency.activated(target)); }
    d.step();
    JAGE_CHECK(d.residency.activated(target));
    // the soak's teleports: every one whose chunk was not active comes in at t + L
    st::SoakOptions o;
    o.sources = 4;
    o.moving = true;
    o.ticks = 900;
    o.paced = false;
    o.teleport_ticks = 200;
    st::SoakResult r;
    JAGE_CHECK(st::run_soak(t.world.parsed, t.world.reader(), o, r, error));
    JAGE_CHECK(r.teleports > 0 && r.teleports_exact > 0 && r.teleports_exact + r.teleports_active + r.teleports_requested == r.teleports && r.teleports_off == 0);
    (void)p::remove_directory(t.folder);
}

JAGE_TEST(residency, the_sequence_and_the_world_are_equal_on_one_four_and_every_worker_and_with_slow_reads) {
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-hash", t, true, 2));
    st::SoakOptions o;
    o.sources = 8;
    o.moving = true;
    o.ticks = 1200;
    o.paced = false;
    o.teleport_ticks = 300;
    o.source.linger_s = 2;
    o.profile.lead_ticks = 10;
    st::SoakResult runs[4];
    const unsigned workers[4] = {1, 4, 0, 4};
    for (int i = 0; i < 4; ++i) {
        const Pool pool(workers[i]);
        o.read_delay_ns = i == 3 ? 3'000'000 : 0;
        std::string error;
        JAGE_CHECK(st::run_soak(t.world.parsed, t.world.reader(), o, runs[i], error));
        std::printf("residency hash: %u workers, read delay %lld ns: sequence %s world %016llx, %llu transitions, %llu activations, %llu deactivations, %llu unloads, stream-late %llu\n",
                    workers[i], static_cast<long long>(o.read_delay_ns), runs[i].sequence.hex().c_str(), static_cast<unsigned long long>(runs[i].world_hash),
                    static_cast<unsigned long long>(runs[i].counters.transitions), static_cast<unsigned long long>(runs[i].counters.activations),
                    static_cast<unsigned long long>(runs[i].counters.deactivations), static_cast<unsigned long long>(runs[i].counters.unloads), static_cast<unsigned long long>(runs[i].counters.late));
    }
    for (int i = 1; i < 4; ++i) JAGE_CHECK(runs[i].sequence == runs[0].sequence && runs[i].world_hash == runs[0].world_hash);
    JAGE_CHECK(runs[0].counters.activations > 20 && runs[0].counters.deactivations > 5 && runs[0].counters.unloads > 5 && runs[3].counters.late > 0);
    (void)p::remove_directory(t.folder);
}

JAGE_TEST(residency, over_the_budget_the_loaded_ring_shrinks_and_a_held_chunk_is_never_refused) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-memory", t, false));
    const st::WorldIndex& index = t.world.parsed;
    // activate radius 1, load radius 3: ring 1 activated, ring 2 held (the margin), ring 3 only loaded
    std::vector<std::uint32_t> active, fixed, loaded;
    for (std::uint32_t c = 0; c < index.chunk_count(); ++c) {
        const std::int32_t r = ring(4, 4, index.covered(c));
        if (r <= 1) active.push_back(c);
        if (r <= 2) fixed.push_back(c);
        else if (r == 3) loaded.push_back(c);
    }
    const auto charge = [&](std::uint32_t c) { const std::uint64_t b = index.package(st::PackageTarget::Server, c)->stored; return b + b / 8; };
    std::uint64_t held = 0, largest = 0;
    for (const std::uint32_t c : fixed) held += charge(c);
    for (const std::uint32_t c : loaded) largest = std::max(largest, charge(c));
    JAGE_CHECK(loaded.size() > 4);
    for (const std::uint64_t budget : {held + 3 * largest, held / 2}) {
        Driver d;
        st::ResidencyProfile profile;
        profile.lead_ticks = 2;
        profile.memory_budget = budget;
        std::string error;
        JAGE_CHECK(d.residency.attach(d.world, index, t.world.reader(), profile, error));
        const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
        d.world.get<st::StreamingSource>(source)->load_radius = 3;
        d.world.get<sc::Transform>(source)->position = centre(4, 4);
        for (int i = 0; i < 60; ++i) d.step();
        for (const std::uint32_t c : active) JAGE_CHECK(d.residency.activated(c));
        for (const std::uint32_t c : fixed) JAGE_CHECK(d.residency.state(c) != st::ChunkState::Unloaded);
        std::uint32_t kept = 0;
        for (const std::uint32_t c : loaded) kept += d.residency.state(c) != st::ChunkState::Unloaded ? 1u : 0u;
        const st::ResidencyCounters& k = d.residency.counters();
        std::printf("residency budget %llu: %zu held chunks (%llu bytes), %zu activated, %u of %zu loaded-ring chunks kept, charged peak %llu, resident peak %llu\n",
                    static_cast<unsigned long long>(budget), fixed.size(), static_cast<unsigned long long>(held), active.size(), kept, loaded.size(),
                    static_cast<unsigned long long>(k.charged_peak), static_cast<unsigned long long>(k.resident_peak));
        if (budget > held) JAGE_CHECK(kept >= 3 && kept < loaded.size() && k.charged_peak <= budget);
        else JAGE_CHECK(kept == 0 && k.charged_peak == held);
    }
    (void)p::remove_directory(t.folder);
}

JAGE_TEST(residency, a_corrupt_or_missing_package_fails_its_chunk_holds_its_border_and_degrades_health) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-corrupt", t, false));
    std::string error;
    const std::uint32_t bad_read = 1, bad_bytes = 8;
    t.world.packages[bad_bytes][70] ^= 0x5A;  // the header's section table: decodes no more
    JAGE_CHECK(st::reindex_memory_world(t.world, error));
    t.world.packages[bad_read][200] ^= 0x01;   // its hash no longer matches: the verified read refuses it
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 3;
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), profile, error));
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<sc::Transform>(source)->position = centre(0, 0);
    for (int i = 0; i < 30; ++i) d.step();
    JAGE_CHECK(d.residency.state(bad_read) == st::ChunkState::Failed && !d.residency.enterable(bad_read) && d.residency.failure(bad_read).find("hash") != std::string_view::npos);
    JAGE_CHECK(d.residency.state(bad_bytes) == st::ChunkState::Failed && !d.residency.enterable(bad_bytes));
    JAGE_CHECK(d.residency.activated(0) && d.residency.activated(9) && d.residency.health() == st::Health::Degraded && d.residency.counters().failures == 2);
    (void)p::remove_directory(t.folder);
}

JAGE_TEST(residency, a_settled_tick_compares_each_sources_cell_and_nothing_else) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-idle", t, false));
    Driver d;
    std::string error;
    st::ResidencyProfile profile;
    profile.lead_ticks = 2;
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), profile, error));
    for (std::uint32_t i = 0; i < 400; ++i) {
        const e::Entity s = d.world.create<sc::Transform, st::StreamingSource>();
        d.world.get<sc::Transform>(s)->position = centre(static_cast<std::int32_t>(i % 8), static_cast<std::int32_t>((i / 8) % 8));
    }
    for (int i = 0; i < 200 && !(d.tick > 10 && d.residency.settled()); ++i) d.step();
    JAGE_CHECK(d.residency.settled());
    (void)d.transforms.update(d.world);
    const st::ResidencyCounters before = d.residency.counters();
    // a quarter second of settled ticks first, so a governor that clocks an idle core down has clocked it up
    const std::int64_t warm = p::monotonic_ns();
    while (p::monotonic_ns() - warm < 250'000'000) {
        d.residency.update(d.world, d.tick);
        d.residency.commit(d.world, d.tick);
        ++d.tick;
    }
    std::int64_t total = 0, worst = 0;
    const int ticks = 1000;
    for (int i = 0; i < ticks; ++i) {
        const std::int64_t c0 = p::thread_cpu_ns();
        d.residency.update(d.world, d.tick);
        d.residency.commit(d.world, d.tick);
        const std::int64_t ns = p::thread_cpu_ns() - c0;
        total += ns;
        worst = std::max(worst, ns);
        ++d.tick;
    }
    std::int64_t clock_total = 0;
    for (int i = 0; i < ticks; ++i) {
        const std::int64_t c0 = p::thread_cpu_ns();
        clock_total += p::thread_cpu_ns() - c0;
    }
    const std::int64_t w0 = p::monotonic_ns();
    for (int i = 0; i < ticks; ++i) {
        d.residency.update(d.world, d.tick);
        d.residency.commit(d.world, d.tick);
        ++d.tick;
    }
    const std::int64_t wall = p::monotonic_ns() - w0;
    const st::ResidencyCounters& after = d.residency.counters();
    JAGE_CHECK(after.recomputes == before.recomputes && after.transitions == before.transitions && d.residency.settled());
    std::printf("residency idle: 400 sources, %d settled ticks, mean %.2f us, max %.2f us (thread CPU, the clock pair alone %.2f us); %.2f us a tick by the wall clock over %d more\n", ticks,
                static_cast<double>(total) / ticks / 1e3, static_cast<double>(worst) / 1e3, static_cast<double>(clock_total) / ticks / 1e3, static_cast<double>(wall) / ticks / 1e3, ticks);
    (void)p::remove_directory(t.folder);
}

// A request made while the chunk still deactivates is cancelled when its source falls back to the load ring, as in Loading and
// Loaded: stepping into the margin as the destroys end then holds the chunk Loaded and never activates it.
JAGE_TEST(residency, a_request_during_deactivation_is_cancelled_when_its_source_leaves_the_ring) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-cancel", t, true));
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 1;
    profile.destroys_per_tick = 1;
    std::string error;
    d.residency.keep_log(true);
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), profile, error));
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    st::StreamingSource& so = *d.world.get<st::StreamingSource>(source);
    so.linger_s = 0;
    so.activate_radius = 0;
    so.load_radius = 3;
    const std::uint32_t c = t.stateful;
    const st::CellRange cover = t.world.parsed.covered(c);
    const std::int32_t dir = cover.x1 + 3 < 8 ? 1 : -1;
    const auto at = [&](std::int32_t hops) {
        std::int32_t x = dir > 0 ? cover.x1 : cover.x0;
        while (ring(x, cover.z0, cover) < hops) x += dir;
        return centre(x, cover.z0);
    };
    d.world.get<sc::Transform>(source)->position = at(0);
    for (int i = 0; i < 8; ++i) d.step();
    JAGE_CHECK(d.residency.activated(c) && d.residency.rows(c).size() > 3);
    d.world.get<sc::Transform>(source)->position = centre(t.sx + 20 * dir, t.sz);
    for (int i = 0; i < 4 && d.residency.state(c) != st::ChunkState::Deactivating; ++i) d.step();
    JAGE_CHECK(d.residency.state(c) == st::ChunkState::Deactivating);
    d.world.get<sc::Transform>(source)->position = at(0);
    const std::uint64_t requested = d.tick;
    d.step();
    d.world.get<sc::Transform>(source)->position = at(2);
    const std::uint64_t left = d.tick;
    d.step();
    JAGE_CHECK(d.residency.state(c) == st::ChunkState::Deactivating && has(d.of(c), st::Transition::Request, requested));
    JAGE_CHECK(has(d.of(c), st::Transition::Cancel, left));
    d.world.get<sc::Transform>(source)->position = at(1);
    for (int i = 0; i < 64 && d.residency.state(c) == st::ChunkState::Deactivating; ++i) d.step();
    for (int i = 0; i < 4; ++i) d.step();
    JAGE_CHECK(d.residency.state(c) == st::ChunkState::Loaded && !d.residency.activated(c));
    (void)p::remove_directory(t.folder);
}

// A content patch that gives a cell a package: the source standing beside it has not moved, and the swap still walks it again.
JAGE_TEST(residency, a_package_swap_walks_every_source_again) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-swap-walk", t, false));
    const std::uint32_t c = t.world.parsed.cell_of(1.5 * kCell, 1.5 * kCell);
    st::MemoryWorld without = t.world;
    without.packages[c].clear();
    std::string error;
    JAGE_CHECK(st::reindex_memory_world(without, error));
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 1;
    JAGE_CHECK(d.residency.attach(d.world, without.parsed, without.reader(), profile, error));
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<sc::Transform>(source)->position = centre(1, 1);
    for (int i = 0; i < 8; ++i) d.step();
    JAGE_CHECK(d.residency.state(c) == st::ChunkState::Unloaded && d.residency.activated(t.world.parsed.cell_of(2.5 * kCell, 1.5 * kCell)));
    std::vector<std::uint32_t> changed;
    JAGE_CHECK(d.residency.swap_packages(d.world, t.world.parsed, t.world.reader(), d.tick, changed, error) && changed.size() == 1 && changed[0] == c);
    for (int i = 0; i < 8; ++i) d.step();
    JAGE_CHECK(d.residency.activated(c));
    (void)p::remove_directory(t.folder);
}

// A chunk whose read or decode failed stays Loading until its activation tick: the loads a start waits for leave it out.
JAGE_TEST(residency, a_bad_package_is_no_pending_load_while_it_waits_for_its_activation) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-pending", t, false));
    std::string error;
    t.world.packages[1][200] ^= 0x01;
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 1'000'000'000;  // no activation tick within the wait's deadline
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), profile, error));
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<sc::Transform>(source)->position = centre(0, 0);
    // the worker's failed decode is the state waited for
    const jage::test::HangDeadline deadline;
    for (int i = 0; (i < 2 || d.residency.pending_loads() != 0) && deadline.open(); ++i) {
        d.step();
        p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(d.residency.pending_loads() == 0);
    JAGE_CHECK(d.residency.counters().loading >= 1);
    JAGE_CHECK(d.residency.state(1) == st::ChunkState::Loading);
    (void)p::remove_directory(t.folder);
}

// A package whose bytes are longer than the length the index names, past the reader's own checks, fails its chunk: the read budget
// counts the index's lengths, so bytes of another length are never decoded or kept.
JAGE_TEST(residency, a_package_of_another_length_than_its_index_names_fails_its_chunk) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-length", t, false));
    std::string error;
    struct Longer { st::PackageReader inner; } longer{t.world.reader()};
    st::PackageReader reader;
    reader.context = &longer;
    reader.exact_lengths = true;
    reader.read = [](void* c, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& err) {
        const auto& l = *static_cast<const Longer*>(c);
        if (!l.inner.read(l.inner.context, chunk, out, err)) return false;
        if (chunk == 1) out.resize(out.size() + 4096, 0);
        return true;
    };
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 3;
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, reader, profile, error));
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<sc::Transform>(source)->position = centre(0, 0);
    for (int i = 0; i < 30; ++i) d.step();
    JAGE_CHECK(d.residency.state(1) == st::ChunkState::Failed && d.residency.failure(1).find("the index names") != std::string_view::npos);
    JAGE_CHECK(d.residency.activated(0) && d.residency.activated(9));
    (void)p::remove_directory(t.folder);
}

namespace {
// A reader that fails one chunk's reads while `broken` is set.
struct Breaking {
    st::PackageReader inner;
    std::uint32_t chunk = st::kNoChunk;
    bool broken = false;
    static bool read(void* c, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& error) {
        Breaking& b = *static_cast<Breaking*>(c);
        if (b.broken && chunk == b.chunk) { error = "broken on purpose"; return false; }
        return b.inner.read(b.inner.context, chunk, out, error);
    }
    [[nodiscard]] st::PackageReader reader() { st::PackageReader r; r.read = &read; r.context = this; return r; }
};
}  // namespace

// A chunk whose refresh fails while it waits to deactivate behind another is no longer deactivated: the counters stay whole.
JAGE_TEST(residency, a_chunk_that_fails_while_due_to_deactivate_is_not_deactivated_again) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-fail-due", t, true));
    Driver d;
    st::ResidencyProfile profile;
    profile.lead_ticks = 1;
    profile.destroys_per_tick = 8;  // a deactivation over a few ticks
    profile.unloads_per_tick = 1;   // the failed chunk waits behind the others' unloads while the deactivation ends
    Breaking b;
    b.inner = t.world.reader();
    std::string error;
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, b.reader(), profile, error));
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<st::StreamingSource>(source)->linger_s = 0;
    d.world.get<sc::Transform>(source)->position = centre(t.sx, t.sz);
    for (int i = 0; i < 12; ++i) d.step();
    JAGE_CHECK(d.residency.counters().activated > 1);
    // the source leaves: one chunk deactivates over several ticks while the others wait their turn
    d.world.get<sc::Transform>(source)->position = centre(t.sx + 20, t.sz + 20);
    std::uint32_t waiting = st::kNoChunk;
    for (int i = 0; i < 40 && waiting == st::kNoChunk; ++i) {
        d.step();
        bool deactivating = false;
        for (std::uint32_t c = 0; c < t.world.parsed.chunk_count(); ++c) deactivating = deactivating || d.residency.state(c) == st::ChunkState::Deactivating;
        if (!deactivating) continue;
        for (std::uint32_t c = 0; c < t.world.parsed.chunk_count(); ++c) if (d.residency.activated(c)) waiting = c;
    }
    JAGE_CHECK(waiting != st::kNoChunk);
    b.chunk = waiting;
    b.broken = true;
    JAGE_CHECK(!d.residency.refresh(d.world, waiting, d.tick, error) && d.residency.state(waiting) == st::ChunkState::Failed);
    // while it waits, the counters match the states each tick
    bool whole = true;
    for (int i = 0; i < 400; ++i) {
        d.step();
        std::uint32_t activated = 0, failed = 0;
        for (std::uint32_t k = 0; k < t.world.parsed.chunk_count(); ++k) {
            activated += d.residency.state(k) == st::ChunkState::Activated || d.residency.state(k) == st::ChunkState::Deactivating ? 1 : 0;
            failed += d.residency.state(k) == st::ChunkState::Failed ? 1 : 0;
        }
        const st::ResidencyCounters& now = d.residency.counters();
        if (whole && (now.failed != failed || now.activated > activated)) {
            std::printf("  tick %d: activated %u (%u by state), failed %u (%u)\n", i, now.activated, activated, now.failed, failed);
            whole = false;
        }
    }
    JAGE_CHECK(whole);
    const st::ResidencyCounters& c = d.residency.counters();
    std::printf("  activated %u loaded %u failed %u charged %llu\n", c.activated, c.loaded, c.failed, static_cast<unsigned long long>(c.charged));
    JAGE_CHECK(c.activated == 0 && c.loaded == 0 && c.loading == 0 && c.charged == 0 && c.charged_peak < (std::uint64_t{1} << 40));
    JAGE_CHECK(c.failed == (d.residency.state(waiting) == st::ChunkState::Failed ? 1u : 0u));
    (void)p::remove_directory(t.folder);
}

// Acceptance: a promoted record of a chunk away from the world's origin stands where its document put it, not at its offset in the block.
JAGE_TEST(residency, a_promoted_record_of_a_chunk_with_a_far_origin_takes_its_document_position) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-promote", t, false));
    const std::int32_t x = 5, z = 6;
    const std::uint32_t c = static_cast<std::uint32_t>(z) * 8 + static_cast<std::uint32_t>(x);
    st::ServerPackage pkg;
    std::string error;
    JAGE_CHECK(st::decode_server_package(t.world.packages[c], pkg, error) && pkg.header.version == st::kPackageVersion && pkg.statics_head.origin[0] == x * kCell);
    // a root collider of the chunk's document and its position there
    sc::WorldGrid grid;
    grid.cell = kCell;
    grid.count_x = grid.count_z = 8;
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(scene_dir(t.project, "world/" + grid.key_of(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z))), issues));
    std::uint64_t stable = 0;
    double want[3] = {};
    for (const sc::LocalId id : doc.all()) {
        const sc::Entity& en = *doc.find(id);
        const auto tr = en.components.find("Transform");
        if (stable != 0 || en.parent.valid() || tr == en.components.end() || en.components.count("Collider") == 0) continue;
        if (std::none_of(pkg.statics.begin(), pkg.statics.end(), [&](const st::StaticRecord& r) { return r.stable == en.stable; })) continue;
        const auto& at = tr->second.find("position")->as_array();
        for (int i = 0; i < 3; ++i) want[i] = at[static_cast<std::size_t>(i)].as_double();
        stable = en.stable;
    }
    JAGE_CHECK(stable != 0);
    Driver d;
    st::ResidencyProfile profile;
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), profile, error));
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<sc::Transform>(source)->position = centre(x, z);
    for (int i = 0; i < 200 && !d.residency.activated(c); ++i) d.step();
    const e::Entity promoted = d.residency.promote(d.world, c, stable, error);
    JAGE_CHECK(d.world.alive(promoted));
    const jage::schema::Vec3 got = d.world.get_read<sc::Transform>(promoted)->position;
    std::printf("  record %llx of chunk (%d, %d): document (%.4f, %.4f, %.4f), promoted (%.4f, %.4f, %.4f)\n", static_cast<unsigned long long>(stable), x, z, want[0], want[1], want[2],
                static_cast<double>(got.x), static_cast<double>(got.y), static_cast<double>(got.z));
    JAGE_CHECK(std::fabs(static_cast<double>(got.x) - want[0]) < 1e-4 && std::fabs(static_cast<double>(got.y) - want[1]) < 1e-4 && std::fabs(static_cast<double>(got.z) - want[2]) < 1e-4);
    JAGE_CHECK(!d.world.has<sc::AffineTransform>(promoted));
    (void)p::remove_directory(t.folder);
}

// A chunk that activates after the world's origin moved has its roots, its joints to the world and its promoted statics at their authored
// places: the rows of a package are in the authored frame, the world in the frame of the origin it has now.
JAGE_TEST(residency, a_chunk_activated_after_an_origin_shift_has_its_roots_at_their_authored_places) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-origin", t, false));
    const std::uint32_t x = 5, z = 6, c = z * 8 + x;
    sc::WorldGrid grid;
    grid.cell = kCell;
    grid.count_x = grid.count_z = 8;
    const std::string name = "world/" + grid.key_of(x, z);
    sc::Document doc;
    std::vector<sc::Issue> issues;
    std::string error;
    JAGE_CHECK(t.project.load_document(name, doc, issues, error));
    namespace j = jage::core::json;
    const auto at = [](double px, double py, double pz) { return j::Value(j::Array{j::Value(px), j::Value(py), j::Value(pz)}); };
    const auto box = [&] { return j::Value(j::Object{{"shape", j::Value("Box")}, {"size", at(1, 1, 1)}}); };
    std::uint64_t lift = 0, sign = 0, stone = 0;
    {
        sc::Entity& en = doc.create("Lift", {});
        en.components["Transform"] = j::Value(j::Object{{"position", at(345.5, 9, 410.25)}});
        en.components["RigidBody"] = j::Value(j::Object{{"motion", j::Value("Kinematic")}});
        en.components["Collider"] = box();
        lift = en.stable;
    }
    {
        sc::Entity& en = doc.create("Sign", {});
        en.components["Transform"] = j::Value(j::Object{{"position", at(350.5, 9, 410.25)}});
        en.components["RigidBody"] = j::Value(j::Object{{"motion", j::Value("Dynamic")}});
        en.components["Collider"] = box();
        en.components["Joint"] = j::Value(j::Object{{"kind", j::Value("Point")}, {"anchor_b", at(350.5, 10, 410.25)}});
        sign = en.stable;
    }
    {
        sc::Entity& en = doc.create("Stone", {});
        en.components["Transform"] = j::Value(j::Object{{"position", at(355.5, 40, 410.25)}});
        en.components["Collider"] = box();
        stone = en.stable;
    }
    JAGE_CHECK(t.project.save_document(name, doc, issues, error));
    st::PackageStats stats;
    std::vector<std::uint8_t> bytes;
    issues.clear();
    JAGE_CHECK(st::bake_server_package(doc, scene_dir(t.project, name), grid, x, z, bytes, stats, issues));
    t.world.packages[c] = std::move(bytes);
    JAGE_CHECK(st::reindex_memory_world(t.world, error));
    Driver d;
    const e::Entity origin = d.world.create<sc::SceneOrigin>();
    d.world.get<sc::SceneOrigin>(origin)->space = sc::WorldSpace::Flat;
    st::ResidencyProfile profile;
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), profile, error));
    const jage::schema::Vec3 shift{777.75f, 0, 333.5f};
    d.world.get<sc::SceneOrigin>(origin)->ecef = {777.75, 0, 333.5};
    const e::Entity source = d.world.create<sc::Transform, st::StreamingSource>();
    const jage::schema::Vec3 middle = centre(static_cast<std::int32_t>(x), static_cast<std::int32_t>(z));
    d.world.get<sc::Transform>(source)->position = {middle.x - shift.x, 0, middle.z - shift.z};
    for (int i = 0; i < 200 && !d.residency.activated(c); ++i) d.step();
    JAGE_CHECK(d.residency.activated(c));
    const auto stands = [&](std::uint64_t stable, double px, double py, double pz) {
        const e::Entity en = e::find_stable(d.world, stable);
        const sc::Transform* tr = d.world.alive(en) ? d.world.get_read<sc::Transform>(en) : nullptr;
        if (tr == nullptr) return false;
        std::printf("  %llx at (%.4f, %.4f, %.4f) of an origin at (%.2f, %.2f)\n", static_cast<unsigned long long>(stable), static_cast<double>(tr->position.x), static_cast<double>(tr->position.y),
                    static_cast<double>(tr->position.z), static_cast<double>(shift.x), static_cast<double>(shift.z));
        return std::fabs(static_cast<double>(tr->position.x) - (px - 777.75)) < 1e-4 && std::fabs(static_cast<double>(tr->position.y) - py) < 1e-4 && std::fabs(static_cast<double>(tr->position.z) - (pz - 333.5)) < 1e-4;
    };
    JAGE_CHECK(stands(lift, 345.5, 9, 410.25));
    JAGE_CHECK(stands(sign, 350.5, 9, 410.25));
    const auto* joint = d.world.get_read<jage::physics::Joint>(e::find_stable(d.world, sign));
    JAGE_CHECK(joint != nullptr && joint->anchor_b.x == 350.5f - shift.x && joint->anchor_b.y == 10.0f && joint->anchor_b.z == 410.25f - shift.z);
    jage::physics::Hit hit;
    JAGE_CHECK(jage::physics::raycast(d.world, {355.5f - shift.x, 45, 410.25f - shift.z}, {0, -1, 0}, 10.0f, hit) && hit.stable_id == stone && std::fabs(hit.point.y - 40.5f) < 1e-3f);
    JAGE_CHECK(d.world.alive(d.residency.promote(d.world, c, stone, error)));
    JAGE_CHECK(stands(stone, 355.5, 40, 410.25));
    (void)p::remove_directory(t.folder);
}

// The rings of a source are in the frame of the chunks, by its Transform, its WorldPosition or the body that carries it, wherever the origin went
JAGE_TEST(residency, a_source_in_a_geodetic_world_activates_its_chunk_after_an_origin_shift) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-geodetic", t, false));
    const std::uint32_t x = 5, z = 6, c = z * 8 + x;
    enum class By { Transform, WorldPosition, Carrier };
    for (const By by : {By::Transform, By::WorldPosition, By::Carrier}) {
        Driver d;
        const e::Entity origin = d.world.create<sc::SceneOrigin>();
        d.world.get<sc::SceneOrigin>(origin)->ecef = d.world.get<sc::SceneOrigin>(origin)->frame_ecef = jage::core::geo::to_ecef({54.5, 10.5, 0});
        std::string error;
        JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), st::ResidencyProfile{}, error));
        sc::SceneOrigin& o = *d.world.get<sc::SceneOrigin>(origin);
        o.ecef = sc::to_world(o, {777.75f, 0, 333.5f});
        const e::Entity source = d.world.create<sc::Transform, sc::LocalToWorld, st::StreamingSource>();
        if (by != By::Transform) JAGE_CHECK(d.world.add(source, e::type_id<sc::WorldPosition>()));
        const e::Entity root = by == By::Carrier ? d.world.create<sc::Transform, sc::LocalToWorld>() : source;
        if (by == By::Carrier) JAGE_CHECK(e::set_parent(d.world, source, root));
        const jage::schema::Vec3 middle = centre(static_cast<std::int32_t>(x), static_cast<std::int32_t>(z));
        JAGE_CHECK(sc::move_to(d.world, root, sc::GridFrame(d.world).to_world({static_cast<double>(middle.x), 0, static_cast<double>(middle.z)})));
        // the outer ring's packages come from the reading thread
        for (const jage::test::HangDeadline wait; !(d.residency.activated(c) && d.residency.resident(source)) && wait.open(); p::sleep_ns(1'000'000)) d.step();
        JAGE_CHECK(d.residency.activated(c) && d.residency.resident(source));
    }
    (void)p::remove_directory(t.folder);
}

// Promoted mirrored, sheared, and TRS-sheared static records keep exact raycast parity (position and normal within 1e-5).
JAGE_TEST(residency, promoted_mirrored_and_sheared_records_keep_affine_parity) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-affine", t, false));
    constexpr std::uint64_t kPromoteMesh = 0x51fa196500000201ull;
    const std::vector<jage::physics::Vec3> pyr_pts = {{-1, 0, -1}, {1, 0, -1}, {1, 0, 1}, {-1, 0, 1}, {0, 1.5f, 0}};
    const std::vector<std::uint32_t> pyr_idx = {0, 2, 1, 0, 3, 2, 0, 1, 4, 1, 2, 4, 2, 3, 4, 3, 0, 4};
    jage::physics::bind_mesh(kPromoteMesh, pyr_pts, pyr_idx);
    sc::Document doc;
    std::vector<sc::Issue> issues;
    std::string error;
    JAGE_CHECK(t.project.load_document("world/000_000", doc, issues, error));
    namespace j = jage::core::json;
    auto arr_d = [](std::initializer_list<double> vs) { j::Array a; for (double v : vs) a.emplace_back(v); return j::Value(std::move(a)); };
    struct Case { const char* name; std::uint64_t stable; jage::physics::Vec3 ray_o; bool expect_affine; };
    std::vector<Case> cases;
    // 1. Authored sheared + mirrored Box
    {
        sc::Entity& sh = doc.create("ShearedMirroredBox", {});
        sh.components["AffineTransform"] = j::Value(j::Object{{"matrix", arr_d({-1.0, 0.0, 0.0, 1.5, 1.0, 0.0, 0.0, 0.0, 1.0, 16.0, 0.5, 20.0})}});
        sh.components["Collider"] = j::Value(j::Object{{"shape", j::Value("Box")}, {"size", arr_d({1.0, 1.0, 1.0})}});
        cases.push_back({"sheared+mirrored Box", sh.stable, {17.0f, 5.0f, 20.0f}, true});
    }
    // 2. Authored mirrored Mesh
    {
        sc::Entity& mm = doc.create("MirroredMesh", {});
        mm.components["AffineTransform"] = j::Value(j::Object{{"matrix", arr_d({-1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 24.0, 0.0, 20.0})}});
        mm.components["Collider"] = j::Value(j::Object{{"shape", j::Value("Mesh")}, {"mesh", j::Value("51fa196500000201")}});
        cases.push_back({"mirrored Mesh", mm.stable, {24.25f, 5.0f, 20.25f}, true});
    }
    // 3. Authored sheared Mesh
    {
        sc::Entity& sm = doc.create("ShearedMesh", {});
        sm.components["AffineTransform"] = j::Value(j::Object{{"matrix", arr_d({1.0, 0.0, 0.0, 1.2, 1.0, 0.0, 0.0, 0.0, 1.0, 32.0, 0.0, 20.0})}});
        sm.components["Collider"] = j::Value(j::Object{{"shape", j::Value("Mesh")}, {"mesh", j::Value("51fa196500000201")}});
        cases.push_back({"sheared Mesh", sm.stable, {33.4f, 5.0f, 20.0f}, true});
    }
    // 4. TRS case b: rotated child Capsule under non-uniformly scaled parent
    {
        sc::Entity& par = doc.create("TrsCapParent", {});
        par.components["Transform"] = j::Value(j::Object{{"position", arr_d({42.0, 1.0, 20.0})}, {"scale", arr_d({2.0, 1.0, 1.0})}});
        sc::Entity& ch = doc.create("TrsCapChild", par.id);
        ch.components["Transform"] = j::Value(j::Object{{"rotation", arr_d({0.0, 0.0, 0.38268343, 0.92387953})}});
        ch.components["Collider"] = j::Value(j::Object{{"shape", j::Value("Capsule")}, {"size", arr_d({0.5, 2.0, 0.5})}});
        cases.push_back({"TRS case b Capsule", ch.stable, {42.0f, 5.0f, 20.0f}, true});
    }
    // 5. TRS case c: rotated child Box under non-uniformly scaled parent
    {
        sc::Entity& par = doc.create("TrsBoxParent", {});
        par.components["Transform"] = j::Value(j::Object{{"position", arr_d({52.0, 1.0, 20.0})}, {"scale", arr_d({2.0, 1.0, 1.0})}});
        sc::Entity& ch = doc.create("TrsBoxChild", par.id);
        ch.components["Transform"] = j::Value(j::Object{{"rotation", arr_d({0.0, 0.0, 0.38268343, 0.92387953})}});
        ch.components["Collider"] = j::Value(j::Object{{"shape", j::Value("Box")}, {"size", arr_d({1.0, 1.0, 1.0})}});
        cases.push_back({"TRS case c Box", ch.stable, {52.2f, 5.0f, 20.0f}, true});
    }
    JAGE_CHECK(t.project.save_document("world/000_000", doc, issues, error));
    sc::WorldGrid grid;
    grid.cell = kCell;
    grid.count_x = grid.count_z = 8;
    std::vector<std::uint8_t> pkg_bytes;
    st::PackageStats ps;
    issues.clear();
    JAGE_CHECK(st::bake_server_package(doc, scene_dir(t.project, "world/000_000"), grid, 0, 0, pkg_bytes, ps, issues));
    t.world.packages[0] = std::move(pkg_bytes);
    JAGE_CHECK(st::reindex_memory_world(t.world, error));
    Driver d;
    st::ResidencyProfile profile;
    JAGE_CHECK(d.residency.attach(d.world, t.world.parsed, t.world.reader(), profile, error));
    const e::Entity src = d.world.create<sc::Transform, st::StreamingSource>();
    d.world.get<sc::Transform>(src)->position = {32.0f, 1.0f, 20.0f};
    for (int i = 0; i < 200 && !d.residency.activated(0); ++i) d.step();
    JAGE_CHECK(d.residency.activated(0));
    for (const Case& c : cases) {
        jage::physics::Hit before;
        JAGE_CHECK(jage::physics::raycast(d.world, c.ray_o, {0, -1, 0}, 10.0f, before) && before.stable_id == c.stable);
        const e::Entity promoted = d.residency.promote(d.world, 0, c.stable, error);
        JAGE_CHECK(d.world.alive(promoted) && (!c.expect_affine || d.world.has<sc::AffineTransform>(promoted)));
        jage::physics::sync(d.world);
        jage::physics::Hit after;
        JAGE_CHECK(jage::physics::raycast(d.world, c.ray_o, {0, -1, 0}, 10.0f, after) && after.entity == promoted);
        const float dx = after.point.x - before.point.x, dy = after.point.y - before.point.y, dz = after.point.z - before.point.z;
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float ndot = after.normal.x * before.normal.x + after.normal.y * before.normal.y + after.normal.z * before.normal.z;
        JAGE_CHECK(dist <= 1e-5f && ndot >= 1.0f - 1e-5f);
    }
    (void)p::remove_directory(t.folder);
}

JAGE_TEST(residency, a_cached_lookup_follows_a_residency_that_attaches_and_ends) {
    const Pool pool(0);
    TestWorld t;
    JAGE_CHECK(make_world("streaming-residency-lookup", t, false));
    e::World world;
    st::ResidencyLookup cache;
    JAGE_CHECK(st::residency_of(world, cache) == nullptr);
    std::string error;
    auto residency = std::make_unique<st::Residency>();
    JAGE_CHECK(residency->attach(world, t.world.parsed, t.world.reader(), st::ResidencyProfile{}, error));
    JAGE_CHECK(st::residency_of(world, cache) == residency.get());
    JAGE_CHECK(st::residency_of(world, cache) == residency.get() && cache.residency == residency.get());
    residency.reset();
    JAGE_CHECK(st::residency_of(world, cache) == nullptr);
}
