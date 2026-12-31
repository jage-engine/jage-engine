// Enableable components, shared values and query operations (manual 06, "Enableable components", "Shared components", "Queries").
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/relayout.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/thread.hpp"
#include "jage/test/test.hpp"

namespace e = jage::ecs;
namespace s = jage::schema;

struct FlPos { float x = 0, y = 0; };
JAGE_COMPONENT(FlPos, 1) { JAGE_FIELD(x); JAGE_FIELD(y); }
struct FlStun { std::int32_t ticks = 0; };
JAGE_COMPONENT(FlStun, 1) { b.enableable(); JAGE_FIELD(ticks); }
struct FlShield { float hp = 0; };
JAGE_COMPONENT(FlShield, 1) { b.enableable(); JAGE_FIELD(hp); }
struct FlTag {};
JAGE_COMPONENT(FlTag, 1) {}

namespace {
constexpr e::TypeId kTeam = jage::core::fnv1a64("FlTeam");

std::size_t rows_of(e::Query& q) {
    std::size_t n = 0;
    q.each_chunk([&](e::ChunkView& v) { for (std::uint32_t r = 0; r < v.count; ++r) n += v.matches(r) ? 1 : 0; });
    return n;
}
e::Query query(e::World& w, std::vector<e::TypeId> all, std::vector<e::TypeId> none = {}, std::vector<e::TypeId> disabled = {}, std::vector<e::TypeId> present = {}) {
    e::QueryDesc d;
    d.all = std::move(all);
    d.none = std::move(none);
    d.disabled = std::move(disabled);
    d.present = std::move(present);
    return e::Query(w, std::move(d));
}
}  // namespace

// A toggle moves no row; `all` skips the row while the bit is off, `disabled`, `present`, `none` and `absent` ask for it explicitly.
JAGE_TEST(enableable, a_toggle_moves_nothing_and_queries_read_the_bit) {
    e::World w;
    std::vector<e::Entity> es;
    for (int i = 0; i < 200; ++i) es.push_back(w.create<FlPos, FlStun>());
    const e::Entity plain = w.create<FlPos>();
    const e::Archetype* before = w.archetype_of(es[7]);
    const std::uint64_t moves = w.chunk_moves();
    for (int i = 0; i < 200; i += 4) w.set_component_enabled(es[static_cast<std::size_t>(i)], e::type_id<FlStun>(), false);
    JAGE_CHECK(w.archetype_of(es[8]) == before && w.chunk_moves() == moves && w.archetype_count() == 2);
    JAGE_CHECK(!w.component_enabled(es[8], e::type_id<FlStun>()) && w.component_enabled(es[9], e::type_id<FlStun>()));
    JAGE_CHECK(w.component_enabled(es[8], e::type_id<FlPos>()) && !w.component_enabled(plain, e::type_id<FlStun>()));
    e::Query on = query(w, {e::type_id<FlStun>()});
    e::Query off = query(w, {e::type_id<FlPos>()}, {}, {e::type_id<FlStun>()});
    e::Query either = query(w, {}, {}, {}, {e::type_id<FlStun>()});
    e::Query without = query(w, {e::type_id<FlPos>()}, {e::type_id<FlStun>()});
    JAGE_CHECK(on.entity_count() == 150 && rows_of(on) == 150);
    JAGE_CHECK(off.entity_count() == 50 && rows_of(off) == 50);
    JAGE_CHECK(either.entity_count() == 200 && rows_of(either) == 200);
    JAGE_CHECK(without.entity_count() == 51 && rows_of(without) == 51);  // the 50 off and the entity without it
    e::QueryDesc lacking;
    lacking.all = {e::type_id<FlPos>()};
    lacking.absent = {e::type_id<FlStun>()};
    e::Query absent(w, lacking);
    JAGE_CHECK(absent.entity_count() == 1 && absent.chunks().size() == 1);  // only the entity without it: an off bit is not absence
    // the entity bit still counts first
    w.set_enabled(es[1], false);
    JAGE_CHECK(on.entity_count() == 149 && either.entity_count() == 199);
}

// `any` holds a row when one of its present enableable types is on, or when one present type has no bit.
JAGE_TEST(enableable, any_needs_one_bit_on) {
    e::World w;
    const e::Entity a = w.create<FlStun, FlShield>();
    const e::Entity b = w.create<FlStun, FlShield>();
    const e::Entity c = w.create<FlStun, FlTag>();
    w.set_component_enabled(a, e::type_id<FlStun>(), false);
    w.set_component_enabled(b, e::type_id<FlStun>(), false);
    w.set_component_enabled(b, e::type_id<FlShield>(), false);
    w.set_component_enabled(c, e::type_id<FlStun>(), false);
    e::QueryDesc d;
    d.any = {e::type_id<FlStun>(), e::type_id<FlShield>(), e::type_id<FlTag>()};
    e::Query q(w, d);
    std::vector<e::Entity> seen;
    q.each_chunk([&](e::ChunkView& v) { for (std::uint32_t r = 0; r < v.count; ++r) if (v.matches(r)) seen.push_back(v.entities()[r]); });
    JAGE_CHECK(seen.size() == 2 && std::find(seen.begin(), seen.end(), a) != seen.end() && std::find(seen.begin(), seen.end(), c) != seen.end());
}

// A toggle stamps the column's change version when the bit changes, never when it stays.
JAGE_TEST(enableable, a_toggle_stamps_the_change_version) {
    e::World w;
    const e::Entity x = w.create<FlPos, FlStun>();
    e::Query q = query(w, {}, {}, {}, {e::type_id<FlStun>()});
    const std::uint32_t created = q.chunks()[0].change_version(e::type_id<FlStun>());
    w.advance_tick();
    w.set_component_enabled(x, e::type_id<FlStun>(), true);
    JAGE_CHECK(q.chunks()[0].change_version(e::type_id<FlStun>()) == created);
    w.set_component_enabled(x, e::type_id<FlStun>(), false);
    JAGE_CHECK(q.chunks()[0].change_version(e::type_id<FlStun>()) == w.tick() && q.chunks()[0].change_version(e::type_id<FlPos>()) == created);
    w.advance_tick();
    JAGE_CHECK(q.chunks()[0].set_component_enabled(0, e::type_id<FlStun>(), true) && q.chunks()[0].change_version(e::type_id<FlStun>()) == w.tick());
    JAGE_CHECK(!q.chunks()[0].set_component_enabled(0, e::type_id<FlPos>(), false));  // no bit to flip
}

// The bit travels with its row: archetype moves, swap-removes, instantiate and command playback.
JAGE_TEST(enableable, the_bit_follows_its_row) {
    e::World w;
    std::vector<e::Entity> es;
    for (int i = 0; i < 10; ++i) es.push_back(w.create<FlPos, FlStun>());
    w.set_component_enabled(es[9], e::type_id<FlStun>(), false);
    w.destroy(es[2]);  // the last row moves into row 2
    JAGE_CHECK(!w.component_enabled(es[9], e::type_id<FlStun>()) && w.component_enabled(es[3], e::type_id<FlStun>()));
    w.add(es[9], e::type_id<FlShield>());
    JAGE_CHECK(!w.component_enabled(es[9], e::type_id<FlStun>()) && w.component_enabled(es[9], e::type_id<FlShield>()));
    const e::Entity copy = w.instantiate(es[9]);
    JAGE_CHECK(!w.component_enabled(copy, e::type_id<FlStun>()) && w.component_enabled(copy, e::type_id<FlShield>()));
    const e::Entity fresh = w.create<FlPos, FlStun>();  // takes the vacated row: its bit starts on
    JAGE_CHECK(w.component_enabled(fresh, e::type_id<FlStun>()));
    w.commands().set_component_enabled(es[4], e::type_id<FlStun>(), false);
    JAGE_CHECK(w.component_enabled(es[4], e::type_id<FlStun>()));
    w.playback();
    JAGE_CHECK(!w.component_enabled(es[4], e::type_id<FlStun>()));
}

// A type declared without an enable bit refuses a toggle with an Error and reads as on.
JAGE_TEST(enableable, a_type_without_a_bit_refuses) {
    e::World w;
    const e::Entity x = w.create<FlPos>();
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    const std::uint64_t hash = e::world_hash(w);
    w.set_component_enabled(x, e::type_id<FlPos>(), false);
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1 && e::world_hash(w) == hash && w.component_enabled(x, e::type_id<FlPos>()));
}

// The bits are state: in the world hash, snapshots, bakes and run log entries; a world without enableable types writes the formats it wrote before.
JAGE_TEST(enableable, the_bits_round_trip_through_every_format) {
    e::World w;
    std::vector<e::Entity> es;
    for (int i = 0; i < 300; ++i) es.push_back(w.create<FlPos, FlStun, FlShield>());
    for (int i = 0; i < 300; i += 3) w.set_component_enabled(es[static_cast<std::size_t>(i)], e::type_id<FlShield>(), false);
    const std::uint64_t h = e::world_hash(w);
    w.set_component_enabled(es[1], e::type_id<FlStun>(), false);
    JAGE_CHECK(e::world_hash(w) != h);
    w.set_component_enabled(es[1], e::type_id<FlStun>(), true);
    JAGE_CHECK(e::world_hash(w) == h);

    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(e::capture(w, bytes, error));
    const auto snap = e::Snapshot::open(bytes, error);
    JAGE_CHECK(snap != nullptr && snap->section_version(e::kWorldSection) == 2);
    e::World back;
    JAGE_CHECK(e::restore(back, *snap, error) && e::world_hash(back) == h && !back.component_enabled(es[3], e::type_id<FlShield>()));

    std::vector<e::Entity> created;
    e::World baked;
    const std::vector<std::uint8_t> bake = e::bake(w);
    JAGE_CHECK(e::load_baked(baked, bake, &created) && created.size() == 300);
    JAGE_CHECK(!baked.component_enabled(created[3], e::type_id<FlShield>()) && baked.component_enabled(created[4], e::type_id<FlShield>()));

    w.commands().set_component_enabled(es[5], e::type_id<FlStun>(), false);
    w.commands().remove_shared(es[6], kTeam);
    e::CommandLogWriter writer;
    std::vector<std::uint8_t> entry, tables;
    JAGE_CHECK(writer.append(w, entry, error));
    writer.write_tables(tables);
    e::CommandLogReader reader;
    JAGE_CHECK(reader.read_tables(tables, error) && reader.apply(back, entry, error));
    JAGE_CHECK(e::world_hash(back) == e::world_hash(w));
    back.playback();
    JAGE_CHECK(!back.component_enabled(es[5], e::type_id<FlStun>()));

    // unused: version 1 sections still restore, bakes without enable bits stay at format 2
    e::World plain;
    for (int i = 0; i < 10; ++i) (void)plain.create<FlPos>();
    const std::vector<std::uint8_t> plain_bake = e::bake(plain);
    std::uint32_t version = 0;
    std::memcpy(&version, plain_bake.data() + 8, 4);
    JAGE_CHECK(version == 2);
    e::SnapshotSection v1{e::kWorldSection, 1, {}};
    JAGE_CHECK(e::capture_world(plain, v1.bytes, error));
    const auto old = e::Snapshot::open(e::build_snapshot(std::span<const e::SnapshotSection>(&v1, 1)), error);
    e::World restored;
    JAGE_CHECK(old != nullptr && e::restore(restored, *old, error) && e::world_hash(restored) == e::world_hash(plain));
}

namespace {
// Flips its rows' FlStun by tick and row (declared write of FlStun).
void flip(e::World& w, e::ChunkView& v, void*) {
    const std::span<const FlPos> p = v.get_read<FlPos>();
    for (std::uint32_t r = 0; r < v.count; ++r)
        if ((static_cast<std::uint32_t>(p[r].x) + w.tick()) % 3 == 0) (void)v.set_component_enabled(r, e::type_id<FlStun>(), !v.component_enabled(r, e::type_id<FlStun>()));
}
// Moves the rows whose FlStun is on and records a toggle of FlShield for every seventh.
void move(e::World& w, e::ChunkView& v, void*) {
    const std::span<FlPos> p = v.get<FlPos>();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        if (!v.enabled(r)) continue;
        p[r].y += 1.0f;
        if (static_cast<std::uint32_t>(p[r].x) % 7 == w.tick() % 7) w.commands().set_component_enabled(v.entities()[r], e::type_id<FlShield>(), p[r].y < 20.0f);
    }
}
std::vector<std::uint64_t> run_toggles(unsigned workers, e::PhaseExecution x) {
    jage::jobs::start(workers);
    std::vector<std::uint64_t> hashes;
    {
        e::World w;
        w.set_phase_execution(x);
        for (int i = 0; i < 4000; ++i) {
            const e::Entity en = w.create<FlPos, FlStun, FlShield>();
            w.get<FlPos>(en)->x = static_cast<float>(i);
        }
        e::Query all_pos = query(w, {}, {}, {}, {e::type_id<FlPos>(), e::type_id<FlStun>()});
        e::Query stunned = query(w, {e::type_id<FlPos>(), e::type_id<FlStun>()});
        std::vector<e::SystemDesc> systems{{"flip", "test", &all_pos, {e::type_id<FlStun>()}, &flip, nullptr, {}},
                                           {"move", "test", &stunned, {e::type_id<FlPos>()}, &move, nullptr, {}}};
        for (int step = 0; step < 40; ++step) {
            w.advance_tick();
            e::run_systems(w, systems);
            w.playback();
            hashes.push_back(e::world_hash(w));
        }
    }
    jage::jobs::stop();
    return hashes;
}
}  // namespace

// Job safety: a system that flips bits declares the type a write, a query that reads bits has it in its read set, so the
// scheduler orders them; the hashes are the same with 1 and N workers, inline and on the pool.
JAGE_TEST(enableable, toggles_in_systems_are_deterministic_across_workers) {
    e::World w;
    e::QueryDesc d;
    d.all = {e::type_id<FlPos>()};
    d.none = {e::type_id<FlStun>(), e::type_id<FlTag>()};
    d.disabled = {e::type_id<FlShield>()};
    const std::vector<e::TypeId> reads = e::Query(w, d).read_set();
    JAGE_CHECK(std::find(reads.begin(), reads.end(), e::type_id<FlStun>()) != reads.end() && std::find(reads.begin(), reads.end(), e::type_id<FlShield>()) != reads.end());
    JAGE_CHECK(std::find(reads.begin(), reads.end(), e::type_id<FlTag>()) == reads.end());  // no bit: an absent column is not read

    const std::uint32_t hw = std::max(2u, jage::platform::hardware_threads());
    const std::vector<std::uint64_t> ref = run_toggles(1, e::PhaseExecution::Parallel);
    JAGE_CHECK(ref.size() == 40 && ref.front() != ref.back());
    for (const unsigned n : {2u, 4u, hw}) JAGE_CHECK(run_toggles(n, e::PhaseExecution::Parallel) == ref);
    JAGE_CHECK(run_toggles(hw, e::PhaseExecution::Inline) == ref);
}

// Shared values partition chunks: set, remove, exact and any-value filters, a filter changed in place, commands.
JAGE_TEST(enableable, readers_restore_unused_bits_to_the_fresh_chunk_state) {
    e::World w;
    const auto id = w.create<FlStun>();
    w.set_component_enabled(id, e::type_id<FlStun>(), false);
    const auto* a = w.archetype_of(id);
    const_cast<std::uint64_t*>(a->entity_bits(0))[0] = 1;
    const_cast<std::uint64_t*>(a->component_bits(0, 0))[0] = 0;
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(e::capture(w, bytes, error));
    const auto snap = e::Snapshot::open(bytes, error);
    e::World restored, baked;
    JAGE_CHECK(snap && e::restore(restored, *snap, error));
    std::vector<e::Entity> created;
    const auto data = e::bake(w);
    JAGE_CHECK(e::load_baked(baked, data, &created));
    if (created.empty() || !restored.alive(id)) { JAGE_CHECK(false); return; }
    for (const auto* back : {restored.archetype_of(id), baked.archetype_of(created.front())}) {
        JAGE_CHECK(back->entity_bits(0)[0] == ~std::uint64_t{0});
        JAGE_CHECK(back->component_bits(0, 0)[0] == ~std::uint64_t{1});
    }
}

JAGE_TEST(shared, a_bake_with_duplicate_shared_keys_is_refused) {
    e::World w, back;
    const auto id = w.create<FlPos>();
    w.set_shared(id, {kTeam, 11});
    w.set_shared(id, {kTeam + 1, 21});
    auto bytes = e::bake(w);
    const std::uint64_t pair[] = {kTeam, 11, kTeam + 1, 21};
    for (std::size_t i = 0; i + sizeof pair <= bytes.size(); ++i) {
        if (std::memcmp(bytes.data() + i, pair, sizeof pair) != 0) continue;
        std::memcpy(bytes.data() + i + 16, pair, 8);
        JAGE_CHECK(!e::load_baked(back, bytes, nullptr) && back.entity_count() == 0);
        return;
    }
    JAGE_CHECK(false);
}

JAGE_TEST(shared, values_partition_chunks_and_filter_queries) {
    e::World w;
    std::vector<e::Entity> es;
    for (int i = 0; i < 1000; ++i) {
        es.push_back(w.create<FlPos>());
        w.set_shared(es.back(), e::SharedValue{kTeam, static_cast<std::uint64_t>(i % 4)});
    }
    JAGE_CHECK(w.archetype_count() == 5 && w.shared_value(es[6], kTeam) == 2 && w.has_shared(es[6], kTeam));
    e::QueryDesc d;
    d.all = {e::type_id<FlPos>()};
    d.shared = {e::SharedValue{kTeam, 3}};
    e::Query team(w, d);
    JAGE_CHECK(team.entity_count() == 250);
    for (const e::ChunkView& v : team.chunks()) JAGE_CHECK(v.shared_value(kTeam) == 3);
    const e::SharedValue one{kTeam, 1};
    team.set_shared_filter(std::span<const e::SharedValue>(&one, 1));
    JAGE_CHECK(team.entity_count() == 250 && team.chunks()[0].shared_value(kTeam) == 1);
    e::QueryDesc any;
    any.shared_types = {kTeam};
    e::Query carrying(w, any);
    w.remove_shared(es[0], kTeam);
    JAGE_CHECK(!w.has_shared(es[0], kTeam) && carrying.entity_count() == 999 && w.archetype_of(es[0])->shared().empty());
    w.commands().set_shared(es[0], e::SharedValue{kTeam, 1});
    w.commands().remove_shared(es[1], kTeam);
    w.playback();
    JAGE_CHECK(w.shared_value(es[0], kTeam) == 1 && !w.has_shared(es[1], kTeam) && team.entity_count() == 250);
}

// count, any, enabling a whole query and destroying a query's entities.
JAGE_TEST(query_ops, count_any_enable_and_destroy) {
    e::World w;
    std::vector<e::Entity> es;
    for (int i = 0; i < 3000; ++i) es.push_back(w.create<FlPos, FlStun>());
    for (int i = 0; i < 100; ++i) (void)w.create<FlTag>();
    e::Query stun = query(w, {e::type_id<FlStun>()});
    e::Query nothing = query(w, {e::type_id<FlShield>()});
    JAGE_CHECK(stun.any() && !nothing.any() && stun.entity_count() == 3000);
    e::Query every = query(w, {}, {}, {}, {e::type_id<FlStun>()});
    w.advance_tick();
    JAGE_CHECK(every.set_component_enabled(e::type_id<FlStun>(), false) == 3000 && !stun.any());
    JAGE_CHECK(every.chunks()[0].change_version(e::type_id<FlStun>()) == w.tick());
    every.set_enabled(false);
    JAGE_CHECK(every.entity_count() == 0 && !w.enabled(es[17]));
    e::QueryDesc incl;
    incl.present = {e::type_id<FlStun>()};
    incl.include_disabled = true;
    e::Query all_rows(w, incl);
    all_rows.set_enabled(true);
    JAGE_CHECK(w.enabled(es[17]) && every.entity_count() == 3000);
    // a filter that holds part of an archetype destroys those rows only
    for (int i = 0; i < 3000; i += 2) w.set_component_enabled(es[static_cast<std::size_t>(i)], e::type_id<FlStun>(), true);
    JAGE_CHECK(stun.destroy_entities() == 1500 && w.entity_count() == 1600 && !w.alive(es[0]) && w.alive(es[1]));
    // inside a step (a CommandScope is open) every operation is refused with an Error and changes nothing
    const std::uint64_t hash = e::world_hash(w), errors = jage::core::diagnostic_counts().error;
    {
        e::CommandScope scope(w, 1, 0);
        JAGE_CHECK(every.destroy_entities() == 0 && every.set_component_enabled(e::type_id<FlStun>(), false) == 0);
        every.set_enabled(false);
    }
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 3 && e::world_hash(w) == hash);
}

// The main thread asks while a worker stands in its CommandScope: refused, and no race under the thread sanitizer, which nothing here orders for it.
JAGE_TEST(query_ops, an_operation_while_a_worker_is_in_a_command_scope_is_refused_without_a_race) {
    jage::jobs::start(2);
    {
        e::World w;
        w.command_barrier();  // a buffer per worker
        (void)w.create<FlPos, FlStun>();
        e::Query q = query(w, {}, {}, {}, {e::type_id<FlStun>()});
        std::atomic<bool> open{false}, refused{false};
        jage::jobs::Counter done;
        jage::jobs::JobDesc job;
        job.name = "in-a-scope";
        job.subsystem = "test";
        job.background = true;  // on the worker, never on this thread
        job.signal = &done;
        job.fn = [&] {
            e::CommandScope scope(w, 1, 0);
            open.store(true, std::memory_order_relaxed);
            while (!refused.load(std::memory_order_relaxed)) jage::platform::yield_thread();
        };
        jage::jobs::run(std::move(job));
        while (!open.load(std::memory_order_relaxed)) jage::platform::yield_thread();
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        while (jage::core::diagnostic_counts().error == errors) (void)q.set_component_enabled(e::type_id<FlStun>(), true);
        refused.store(true, std::memory_order_relaxed);
        jage::jobs::wait(done);
        JAGE_CHECK(q.set_component_enabled(e::type_id<FlStun>(), false) == 1);
    }
    jage::jobs::stop();
}

// A thread the pool does not know is refused with an Error; before, the check itself ended the process as if that thread recorded commands.
JAGE_TEST(query_ops, an_operation_on_a_thread_outside_the_pool_is_refused_with_an_error) {
    jage::jobs::start(2);
    {
        e::World w;
        (void)w.create<FlPos, FlStun>();
        e::Query q = query(w, {}, {}, {}, {e::type_id<FlStun>()});
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        std::size_t changed = 99;
        {
            jage::test::Thread outside([&] { changed = q.set_component_enabled(e::type_id<FlStun>(), false); });
            outside.join();
        }
        JAGE_CHECK(changed == 0 && jage::core::diagnostic_counts().error == errors + 1);
        JAGE_CHECK(q.set_component_enabled(e::type_id<FlStun>(), false) == 1);
    }
    jage::jobs::stop();
}

// Destroying every row of an archetype at once leaves the state per-row destroys in query order leave.
JAGE_TEST(query_ops, destroying_whole_archetypes_equals_destroying_rows) {
    auto build = [](e::World& w) {
        for (int i = 0; i < 2500; ++i) {
            const e::Entity x = i % 3 == 0 ? w.create<FlPos, FlTag>() : w.create<FlPos, FlStun>();
            w.get<FlPos>(x)->x = static_cast<float>(i);
            if (i % 5 == 0) w.set_enabled(x, false);
        }
    };
    e::World a, b;
    build(a);
    build(b);
    e::QueryDesc d;
    d.all = {e::type_id<FlPos>()};
    d.include_disabled = true;
    e::Query qa(a, d), qb(b, d);
    std::vector<e::Entity> rows;
    qb.each_chunk([&](e::ChunkView& v) { for (std::uint32_t r = 0; r < v.count; ++r) rows.push_back(v.entities()[r]); });
    for (const e::Entity x : rows) b.destroy(x);
    JAGE_CHECK(qa.destroy_entities() == 2500 && a.entity_count() == 0);
    JAGE_CHECK(e::world_hash(a) == e::world_hash(b) && a.chunk_count() == b.chunk_count());
    for (int i = 0; i < 700; ++i) { (void)a.create<FlPos, FlStun>(); (void)b.create<FlPos, FlStun>(); }
    JAGE_CHECK(e::world_hash(a) == e::world_hash(b));
}

namespace {
struct DestroySeen { const e::World* world = nullptr; std::vector<std::uint64_t> ids; std::size_t dead_at_hook = 0; };
DestroySeen* g_destroy_seen = nullptr;
void note_destroyed_entity(e::World& w, e::Entity x) {
    if (g_destroy_seen == nullptr || g_destroy_seen->world != &w) return;
    g_destroy_seen->ids.push_back(x.id());
    if (!w.alive(x)) ++g_destroy_seen->dead_at_hook;
}
const bool g_destroy_hook_registered = (e::on_entity_destroy(&note_destroyed_entity), true);
}  // namespace

JAGE_TEST(query_ops, destroying_a_whole_archetype_calls_the_destroy_hooks_in_row_order) {
    JAGE_CHECK(g_destroy_hook_registered);
    e::World w;
    for (int i = 0; i < 3000; ++i) {
        const e::Entity x = w.create<FlPos, FlTag>();
        if (i % 7 == 0) w.set_enabled(x, false);
    }
    const e::Entity other = w.create<FlPos>();
    e::QueryDesc d;
    d.all = {e::type_id<FlTag>()};
    d.include_disabled = true;
    e::Query q(w, d);
    std::vector<std::uint64_t> rows;
    q.each_chunk([&](e::ChunkView& v) { for (std::uint32_t r = 0; r < v.count; ++r) rows.push_back(v.entities()[r].id()); });
    JAGE_CHECK(rows.size() == 3000 && q.chunks().size() > 1);
    DestroySeen seen{&w, {}, 0};
    g_destroy_seen = &seen;
    const std::size_t destroyed = q.destroy_entities();
    g_destroy_seen = nullptr;
    JAGE_CHECK(destroyed == 3000 && w.entity_count() == 1 && w.alive(other));
    JAGE_CHECK(seen.ids == rows && seen.dead_at_hook == 0);
}

// A bake whose column records are swapped (two columns of one size) is refused, never loaded with bits in the wrong slot.
JAGE_TEST(enableable, a_bake_with_columns_out_of_order_is_refused) {
    e::World w;
    for (int i = 0; i < 5; ++i) w.set_component_enabled(w.create<FlStun, FlShield>(), e::type_id<FlShield>(), i % 2 == 0);
    std::vector<std::uint8_t> bytes = e::bake(w);
    const e::TypeId lo = std::min(e::type_id<FlStun>(), e::type_id<FlShield>()), hi = std::max(e::type_id<FlStun>(), e::type_id<FlShield>());
    std::size_t at = 0;
    for (std::size_t i = 0; i + 32 <= bytes.size() && at == 0; ++i) {
        e::TypeId a = 0, b = 0;
        std::memcpy(&a, bytes.data() + i, 8);
        std::memcpy(&b, bytes.data() + i + 24, 8);
        if (a == lo && b == hi) at = i;
    }
    JAGE_CHECK(at != 0);
    std::uint8_t first[24];
    std::memcpy(first, bytes.data() + at, 24);
    std::memmove(bytes.data() + at, bytes.data() + at + 24, 24);
    std::memcpy(bytes.data() + at + 24, first, 24);
    e::World back;
    JAGE_CHECK(!e::load_baked(back, bytes, nullptr) && back.entity_count() == 0);
}

// A component stashed and restored across a layout change keeps its off bits while the type stays enableable.
JAGE_TEST(enableable, a_relayout_keeps_the_off_bits) {
    e::World w;
    std::vector<e::Entity> es;
    for (int i = 0; i < 6; ++i) es.push_back(w.create<FlPos, FlStun>());
    w.set_component_enabled(es[1], e::type_id<FlStun>(), false);
    w.set_component_enabled(es[4], e::type_id<FlStun>(), false);
    e::ComponentStash stash;
    std::string error;
    JAGE_CHECK(e::stash_component(w, e::type_id<FlStun>(), stash, error) && stash.disabled.size() == 2);
    std::vector<s::Issue> issues;
    e::restore_component(w, stash, issues);
    JAGE_CHECK(issues.empty() && !w.component_enabled(es[1], e::type_id<FlStun>()) && !w.component_enabled(es[4], e::type_id<FlStun>()) && w.component_enabled(es[2], e::type_id<FlStun>()));
}

// A row or word past the chunk's count reads no bit array: 0 for every index, the 32-bit word index included.
JAGE_TEST(enableable, rows_past_the_count_read_nothing) {
    e::World w;
    const e::Entity a = w.create<FlPos, FlStun>();
    w.set_component_enabled(a, e::type_id<FlStun>(), false);
    e::Query q = query(w, {e::type_id<FlPos>()}, {}, {e::type_id<FlStun>()});
    std::size_t views = 0;
    q.each_chunk([&](e::ChunkView& v) {
        ++views;
        const std::uint32_t words = w.archetype_of(a)->bit_words();
        JAGE_CHECK(v.matches(0) && !v.matches(v.count) && !v.matches(words * 64) && !v.matches(0xFFFFFFFFu));
        JAGE_CHECK(v.row_word(words) == 0 && v.row_word(0x04000000u) == 0 && v.row_word(0xFFFFFFFFu) == 0);
    });
    JAGE_CHECK(views == 1);
}
