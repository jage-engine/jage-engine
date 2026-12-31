#include "jage/ecs/determinism.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace e = jage::ecs;
namespace s = jage::schema;

struct Position { s::Vec3 v{}; };
JAGE_COMPONENT(Position, 1) { JAGE_FIELD(v); }
struct Velocity { s::Vec3 v{}; };
JAGE_COMPONENT(Velocity, 1) { JAGE_FIELD(v); }
struct Health { float hp = 100; };
JAGE_COMPONENT(Health, 1) { JAGE_FIELD(hp); }
struct Dead {};
JAGE_COMPONENT(Dead, 1) {}
struct Inventory { s::Buffer<std::int32_t> items{}; };
JAGE_COMPONENT(Inventory, 1) { JAGE_FIELD(items); }
struct MeshKey { std::uint64_t mesh = 0; };
JAGE_COMPONENT(MeshKey, 1) { JAGE_FIELD(mesh); }

JAGE_TEST(entities, create_destroy_generations_and_components) {
    e::World w;
    const e::Entity a = w.create<Position, Velocity>();
    const e::Entity b = w.create<Position>();
    JAGE_CHECK(w.alive(a) && w.alive(b) && w.entity_count() == 2 && w.archetype_count() == 2);
    JAGE_CHECK(w.has<Position>(a) && w.has<Velocity>(a) && !w.has<Velocity>(b));
    w.get<Position>(a)->v = {1, 2, 3};
    w.set(b, Velocity{{4, 5, 6}});
    JAGE_CHECK(w.has<Velocity>(b) && w.get_read<Velocity>(b)->v.z == 6 && w.get_read<Position>(a)->v.y == 2);
    w.remove(a, e::type_id<Velocity>());
    JAGE_CHECK(!w.has<Velocity>(a) && w.get_read<Position>(a)->v.x == 1);
    w.destroy(a);
    JAGE_CHECK(!w.alive(a) && w.entity_count() == 1 && w.get<Position>(a) == nullptr);
    const e::Entity c = w.create<Health>();
    JAGE_CHECK(c.index == a.index && c.generation != a.generation && !w.alive(a) && w.alive(c));
    JAGE_CHECK(w.get_read<Health>(c)->hp == 100);  // defaults from the schema
    w.add(c, e::type_id<Dead>());
    JAGE_CHECK(w.has<Dead>(c));
    JAGE_CHECK(!w.alive(e::kNullEntity));
}

JAGE_TEST(chunks, missing_columns_are_empty_in_a_populated_chunk) {
    e::World w;
    (void)w.create<Position>();
    (void)w.create<Position>();
    e::Query q(w, e::QueryDesc{.all = {e::type_id<Position>()}});
    JAGE_CHECK(q.chunks().size() == 1);
    q.each_chunk([](e::ChunkView& v) {
        const auto read = v.get_read<Velocity>();
        const auto write = v.get<Velocity>();
        JAGE_CHECK(read.size() == 0 && read.data() == nullptr);
        JAGE_CHECK(write.size() == 0 && write.data() == nullptr);
        JAGE_CHECK(v.count == 2 && v.get<Position>().size() == v.count);
        JAGE_CHECK(v.get_read<Position>().size() == v.count);
    });
}

// Write stamps and enabled stamps advance without a tick change while world_hash stays unchanged.
JAGE_TEST(chunks, write_stamp_and_enabled_stamp_advance_without_tick_leaving_world_hash_unchanged) {
    e::World a, b;
    a.advance_tick();
    b.advance_tick();
    const e::Entity ea = a.create<Position>();
    const e::Entity eb = b.create<Position>();
    a.get<Position>(ea)->v = {1, 2, 3};
    b.get<Position>(eb)->v = {1, 2, 3};
    e::Query qa(a, e::QueryDesc{{e::type_id<Position>()}, {}, {}, {}, true});
    const std::uint32_t tick_before = a.tick();
    const std::uint64_t ws0 = qa.chunks()[0].write_stamp(e::type_id<Position>());
    const std::uint64_t es0 = qa.chunks()[0].enabled_stamp();
    JAGE_CHECK(ws0 > 0 && es0 > 0);
    // Repeated writes on the same tick advance write_stamp while change_version stays at tick.
    a.get<Position>(ea)->v = {4, 5, 6};
    a.get<Position>(ea)->v = {1, 2, 3};
    const std::uint64_t ws1 = qa.chunks()[0].write_stamp(e::type_id<Position>());
    JAGE_CHECK(ws1 > ws0 && qa.chunks()[0].change_version(e::type_id<Position>()) == tick_before);
    // Toggling enabled on the same tick advances enabled_stamp while enabled_version stays at tick.
    a.set_enabled(ea, false);
    const std::uint64_t es1 = qa.chunks()[0].enabled_stamp();
    a.set_enabled(ea, true);
    const std::uint64_t es2 = qa.chunks()[0].enabled_stamp();
    JAGE_CHECK(es1 > es0 && es2 > es1 && qa.chunks()[0].enabled_version() == tick_before);
    // world_hash ignores write_stamp and enabled_stamp: both worlds hold identical state and tick versions.
    b.set_enabled(eb, true);
    JAGE_CHECK(e::world_hash(a) == e::world_hash(b));
}

JAGE_TEST(chunks, swap_remove_versions_enable_bits_buffers_and_shared) {
    e::World w;
    std::vector<e::Entity> ents;
    for (int i = 0; i < 1000; ++i) { ents.push_back(w.create<Position>()); w.get<Position>(ents.back())->v.x = static_cast<float>(i); }
    const auto* arch = w.archetypes()[0].get();
    JAGE_CHECK(arch->capacity() > 500 && arch->chunk_count() == (1000 + arch->capacity() - 1) / arch->capacity());
    w.destroy(ents[10]);
    JAGE_CHECK(w.get_read<Position>(ents[999])->v.x == 999 && w.get_read<Position>(ents[11])->v.x == 11);
    w.advance_tick();
    e::QueryDesc pd; pd.all = {e::type_id<Position>()};
    e::Query q(w, pd);
    std::uint32_t before = q.chunks()[0].change_version(e::type_id<Position>());
    JAGE_CHECK(before < w.tick());
    (void)q.chunks()[0].get<Position>();  // a write access stamps the column
    JAGE_CHECK(q.chunks()[0].change_version(e::type_id<Position>()) == w.tick());
    w.set_enabled(ents[0], false);
    JAGE_CHECK(!w.enabled(ents[0]) && w.enabled(ents[1]));
    JAGE_CHECK(q.entity_count() == 998);
    e::QueryDesc all; all.all = {e::type_id<Position>()}; all.include_disabled = true;
    JAGE_CHECK(e::Query(w, all).entity_count() == 999);
    const e::Entity inv = w.create<Inventory>();
    w.get<Inventory>(inv)->items = {1, 2, 3};
    const e::Entity inv2 = w.create<Inventory>();
    w.get<Inventory>(inv2)->items = {9};
    w.destroy(inv);  // swap-remove relocates a buffer-bearing component
    JAGE_CHECK(w.get_read<Inventory>(inv2)->items.size() == 1 && w.get_read<Inventory>(inv2)->items[0] == 9);
    w.add(inv2, e::type_id<Position>());  // archetype move copies the vector
    JAGE_CHECK(w.get_read<Inventory>(inv2)->items[0] == 9);
    const e::Entity m1 = w.create<MeshKey>(), m2 = w.create<MeshKey>(), m3 = w.create<MeshKey>();
    w.set_shared(m1, e::SharedValue{e::type_id<MeshKey>(), 7});
    w.set_shared(m2, e::SharedValue{e::type_id<MeshKey>(), 7});
    w.set_shared(m3, e::SharedValue{e::type_id<MeshKey>(), 8});
    JAGE_CHECK(w.shared_value(m1, e::type_id<MeshKey>()) == 7 && w.shared_value(m3, e::type_id<MeshKey>()) == 8);
    e::QueryDesc shared; shared.all = {e::type_id<MeshKey>()}; shared.shared = {e::SharedValue{e::type_id<MeshKey>(), 7}};
    JAGE_CHECK(e::Query(w, shared).entity_count() == 2);
}

JAGE_TEST(queries, all_none_any_and_chunk_iteration) {
    e::World w;
    for (int i = 0; i < 300; ++i) {
        const e::Entity a = w.create<Position, Velocity>();
        w.get<Velocity>(a)->v = {1, 0, 0};
        if (i % 3 == 0) w.add(a, e::type_id<Dead>());
    }
    for (int i = 0; i < 50; ++i) w.create<Position>();
    e::QueryDesc d; d.all = {e::type_id<Position>(), e::type_id<Velocity>()}; d.none = {e::type_id<Dead>()};
    e::Query q(w, d);
    JAGE_CHECK(q.entity_count() == 200);
    std::size_t rows = 0;
    q.each_chunk([&](e::ChunkView& v) {
        auto p = v.get<Position>();
        auto vel = v.get_read<Velocity>();
        for (std::uint32_t r = 0; r < v.count; ++r) { p[r].v.x += vel[r].v.x; ++rows; }
    });
    JAGE_CHECK(rows == 200);
    e::QueryDesc anyd; anyd.any = {e::type_id<Dead>(), e::type_id<Velocity>()};
    JAGE_CHECK(e::Query(w, anyd).entity_count() == 300);
    const e::Entity late = w.create<Position, Velocity>();  // a new archetype? no: existing; a new entity refreshes views
    JAGE_CHECK(q.entity_count() == 201 && w.alive(late));
}

JAGE_TEST(hierarchy, parent_child_depth_cycles_and_subtree_destroy) {
    e::World w;
    const e::Entity root = w.create<Position>(), a = w.create<Position>(), b = w.create<Position>(), c = w.create<Position>();
    JAGE_CHECK(e::set_parent(w, a, root) && e::set_parent(w, b, a) && e::set_parent(w, c, b));
    JAGE_CHECK(e::parent_of(w, a) == root && e::children_of(w, root).size() == 1 && e::children_of(w, root)[0].id == a.id());
    JAGE_CHECK(e::depth_of(w, root) == 0 && e::depth_of(w, a) == 1 && e::depth_of(w, c) == 3);
    JAGE_CHECK(!e::set_parent(w, root, c));  // cycle refused
    JAGE_CHECK(!e::set_parent(w, a, a) && e::parent_of(w, a) == root);
    JAGE_CHECK(e::is_descendant(w, c, root) && !e::is_descendant(w, root, c));
    JAGE_CHECK(e::set_parent(w, b, root));  // reparent keeps the subtree, recomputes depths
    JAGE_CHECK(e::children_of(w, a).empty() && !w.has<e::Children>(a) && e::depth_of(w, c) == 2);
    JAGE_CHECK(e::detach(w, b) && !w.has<e::Parent>(b) && e::depth_of(w, c) == 1 && e::children_of(w, root).size() == 1);
    e::destroy_subtree(w, b);
    JAGE_CHECK(!w.alive(b) && !w.alive(c) && w.alive(root) && w.alive(a));
    w.destroy(root);
    JAGE_CHECK(w.alive(a) && e::parent_of(w, a) == root);  // dangling by design: the document layer validates refs
}

JAGE_TEST(hierarchy, destroying_children_keeps_only_live_siblings_in_order) {
    e::World w;
    const e::Entity root = w.create<Position>(), a = w.create<Health>(), b = w.create<Dead>(), c = w.create<Health>();
    JAGE_CHECK(e::set_parent(w, a, root) && e::set_parent(w, b, root) && e::set_parent(w, c, root));
    w.commands().destroy(b);
    w.playback();
    const auto remaining = e::children_of(w, root);
    JAGE_CHECK(remaining.size() == 2 && remaining[0].id == a.id() && remaining[1].id == c.id());
    e::QueryDesc d;
    d.all = {e::type_id<Health>()};
    e::Query children(w, d);
    JAGE_CHECK(children.destroy_entities() == 2 && e::children_of(w, root).empty() && w.alive(root));
}

JAGE_TEST(hierarchy, consecutive_destroy_commands_scan_a_shared_parent_once) {
    e::World w;
    const e::Entity root = w.create<Position>();
    std::vector<e::Entity> children;
    std::vector<std::uint64_t> survivors;
    for (unsigned i = 0; i < 128; ++i) {
        const e::Entity child = w.create<Health>();
        JAGE_CHECK(e::set_parent(w, child, root));
        children.push_back(child);
        if (i % 2 != 0) survivors.push_back(child.id());
    }
    for (unsigned group = 0; group < 2; ++group) {
        e::CommandScope scope(w, group, 0);
        for (std::size_t i = 2 * group; i < children.size(); i += 4)
            w.commands().destroy(children[i]);
    }
    w.playback();
    JAGE_CHECK(w.destroy_links_examined() == children.size());
    JAGE_CHECK(std::ranges::equal(e::children_of(w, root), survivors, {}, &s::EntityRef::id));
}

JAGE_TEST(hierarchy, destroying_the_last_child_matches_detaching_it_first) {
    const auto hash_after_destroy = [](bool detach_first) {
        e::World w;
        const e::Entity root = w.create<Position>(), child = w.create<Health>();
        JAGE_CHECK(e::set_parent(w, child, root));
        if (detach_first) JAGE_CHECK(e::detach(w, child));
        w.destroy(child);
        JAGE_CHECK(!w.has<e::Children>(root));
        return e::world_hash(w);
    };
    JAGE_CHECK(hash_after_destroy(false) == hash_after_destroy(true));
}

JAGE_TEST(hierarchy, bulk_destroy_visits_a_shared_child_list_once_across_archetypes) {
    e::World w;
    const e::Entity root = w.create<Position>();
    constexpr unsigned count = 4096;
    std::vector<std::uint64_t> survivors;
    for (unsigned i = 0; i < count; ++i) {
        const e::Entity child = i % 2 == 0 ? w.create<Health>() : w.create<Health, Position>();
        JAGE_CHECK(e::set_parent(w, child, root));
        if (i % 4 == 0) {
            w.set_enabled(child, false);
            survivors.push_back(child.id());
        }
    }
    e::QueryDesc d;
    d.all = {e::type_id<Health>()};
    JAGE_CHECK(e::Query(w, d).destroy_entities() == count - survivors.size());
    JAGE_CHECK(w.destroy_links_examined() == count);
    const auto siblings = e::children_of(w, root);
    JAGE_CHECK(std::ranges::equal(siblings, survivors, {}, &s::EntityRef::id));
}

struct Link { s::EntityRef target{}; };
JAGE_COMPONENT(Link, 1) { JAGE_FIELD(target); }

// Instantiating a subtree: the copy has its own children, references inside the subtree follow, outside ones stay
JAGE_TEST(hierarchy, instantiate_subtree_copies_the_children_and_remaps_inner_references) {
    e::World w;
    const e::Entity outside = w.create<Position>();
    const e::Entity root = w.create<Position>(), a = w.create<Link>(), b = w.create<Link>();
    JAGE_CHECK(e::set_parent(w, a, root) && e::set_parent(w, b, root));
    w.get<Link>(a)->target = s::EntityRef{b.id()};
    w.get<Link>(b)->target = s::EntityRef{outside.id()};
    const e::Entity copy = e::instantiate_subtree(w, root);
    const auto kids = e::children_of(w, copy);
    JAGE_CHECK(copy.valid() && copy != root && kids.size() == 2);
    const e::Entity ca = e::Entity::from_id(kids[0].id), cb = e::Entity::from_id(kids[1].id);
    JAGE_CHECK(ca != a && cb != b && e::parent_of(w, ca) == copy && e::parent_of(w, cb) == copy);
    JAGE_CHECK(w.get<Link>(ca)->target.id == cb.id() && w.get<Link>(cb)->target.id == outside.id());
    JAGE_CHECK(e::children_of(w, root).size() == 2 && e::parent_of(w, a) == root);
}

// A value set at playback that names an entity the same buffer created names the created entity
JAGE_TEST(commands, a_set_value_naming_a_created_placeholder_names_the_created_entity) {
    e::World w;
    const e::Entity connection = w.create<Link>();
    e::CommandBuffer& cb = w.commands();
    const e::Entity ship = cb.create<Position>();
    cb.set(connection, Link{s::EntityRef{ship.id()}});
    w.playback();
    const e::Entity target = e::Entity::from_id(w.get_read<Link>(connection)->target.id);
    JAGE_CHECK(w.alive(target) && w.has<Position>(target) && (target.generation & e::CommandBuffer::kPlaceholder) == 0);
}

// identical worlds bake to the same bytes even when the allocator hands out dirty memory
JAGE_TEST(baked, identical_worlds_bake_identically_on_dirty_heap_memory) {
    const auto build = [] {
        e::World w;
        for (int i = 0; i < 37; ++i) { const e::Entity en = w.create<Position, Velocity>(); w.get<Position>(en)->v.x = static_cast<float>(i); }
        return e::bake(w);
    };
    const std::vector<std::uint8_t> first = build();
    // leave chunk-sized blocks full of a pattern in the allocator's free lists
    std::vector<std::uint8_t*> dirty;
    for (int i = 0; i < 64; ++i) { auto* p = new std::uint8_t[e::kChunkSize]; std::fill(p, p + e::kChunkSize, std::uint8_t{0xA5}); dirty.push_back(p); }
    for (std::uint8_t* p : dirty) delete[] p;
    const std::vector<std::uint8_t> second = build();
    JAGE_CHECK(first == second);
}

JAGE_TEST(baked, bake_and_load_map_trivial_blocks_and_remap_references) {
    e::World src;
    std::vector<e::Entity> ents;
    for (int i = 0; i < 700; ++i) { ents.push_back(src.create<Position, Velocity>()); src.get<Position>(ents.back())->v.x = static_cast<float>(i); }
    const e::Entity l1 = src.create<Link>(), l2 = src.create<Link>();
    src.get<Link>(l1)->target = s::EntityRef{ents[5].id()};
    src.get<Link>(l2)->target = s::EntityRef{l1.id()};
    const e::Entity inv = src.create<Inventory>();
    src.get<Inventory>(inv)->items = {7, 8};
    src.set_shared(ents[0], e::SharedValue{e::type_id<MeshKey>(), 11});
    src.set_enabled(ents[1], false);
    const std::vector<std::uint8_t> bytes = e::bake(src);
    JAGE_CHECK(bytes.size() > 2 * e::kChunkSize);
    const jage::test::TempDir path_tmp_1("baked-test");
    const std::string path = path_tmp_1.child("file.bin");
    JAGE_CHECK(jage::platform::write_file(path, bytes));
    jage::platform::MappedFile mapped;
    JAGE_CHECK(mapped.open(path));
    e::World dst;
    std::vector<e::Entity> created;
    JAGE_CHECK(e::load_baked(dst, mapped.bytes(), &created));
    JAGE_CHECK(created.size() == 703 && dst.entity_count() == 703);
    e::QueryDesc d; d.all = {e::type_id<Position>(), e::type_id<Velocity>()};
    e::Query q(dst, d);
    JAGE_CHECK(q.entity_count() == 699);  // one disabled row
    float sum = 0;
    q.each_chunk([&](e::ChunkView& v) { for (auto& p : v.get_read<Position>()) sum += p.v.x; });
    JAGE_CHECK(sum == 700.0f * 699.0f / 2.0f);
    e::QueryDesc ld; ld.all = {e::type_id<Link>()};
    e::Query lq(dst, ld);
    int resolved = 0;
    lq.each_chunk([&](e::ChunkView& v) {
        auto links = v.get_read<Link>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const e::Entity t = e::Entity::from_id(links[r].target.id);
            if (dst.alive(t) && (dst.has<Position>(t) || dst.has<Link>(t))) ++resolved;
        }
    });
    JAGE_CHECK(resolved == 2);
    e::QueryDesc id; id.all = {e::type_id<Inventory>()};
    e::Query iq(dst, id);
    iq.each_chunk([&](e::ChunkView& v) { JAGE_CHECK(v.get_read<Inventory>()[0].items.size() == 2 && v.get_read<Inventory>()[0].items[1] == 8); });
    e::QueryDesc sd; sd.all = {e::type_id<Position>()}; sd.shared = {e::SharedValue{e::type_id<MeshKey>(), 11}};
    JAGE_CHECK(e::Query(dst, sd).entity_count() == 1);
    // writing into a mapped chunk copies it first; the file stays untouched
    q.each_chunk([&](e::ChunkView& v) { v.get<Position>()[0].v.x = -1; });
    std::vector<std::uint8_t> again;
    JAGE_CHECK(jage::platform::read_file(path, again) && again == bytes);
    JAGE_CHECK(jage::platform::remove_file(path));
}

namespace {
// The model clock: one per thread, advanced only by the chunk functions below, so a phase measures the model time of its rows on any host.
constinit thread_local std::int64_t t_model_ns = 0;
std::int64_t model_clock() noexcept { return t_model_ns; }
// a system whose rows cost `*user` dependent multiply-adds and `*user` model nanoseconds, recording a create per 64 rows
void costly(e::World& w, e::ChunkView& v, void* user) {
    const std::uint32_t iters = *static_cast<const std::uint32_t*>(user);
    auto h = v.get<Health>();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        auto x = static_cast<std::uint64_t>(h[r].hp) + r;
        for (std::uint32_t i = 0; i < iters; ++i) x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        h[r].hp = static_cast<float>(x >> 40);
        if (r % 64 == 0) { const e::Entity c = w.commands().create<Position>(); w.commands().set(c, Position{{h[r].hp, 0, 0}}); }
    }
    t_model_ns += static_cast<std::int64_t>(iters) * v.count;
}
// `costly` with a stall: the first call takes model time as a worker the host preempts does
struct Stalling {
    std::uint32_t iters = 1;
    std::atomic<bool> stalled{false};
    std::int64_t stall_ns = 0;
};
void stalling(e::World& w, e::ChunkView& v, void* user) {
    auto& s = *static_cast<Stalling*>(user);
    if (!s.stalled.exchange(true)) t_model_ns += s.stall_ns;
    costly(w, v, &s.iters);
}
// `costly` on a host that is slow in wall time: each chunk call really takes a millisecond, the model clock does not see it
void slow_host(e::World& w, e::ChunkView& v, void* user) {
    jage::platform::sleep_ns(1'000'000);
    costly(w, v, user);
}
struct PhaseRun {
    std::uint64_t hash = 0;
    e::PhaseStats stats;
    float ns_per_row = 0;
};
// `phases` phases of `costly` over `rows` entities on a pool of `workers`, executed as `x`, measured by `clock` (null: the platform clock)
PhaseRun run_phases(unsigned workers, e::PhaseExecution x, std::size_t rows, std::uint32_t iters, int phases, std::uint32_t dispatch_ns = e::kDefaultDispatchCostNs, e::PhaseClock clock = &model_clock,
                    void (*fn)(e::World&, e::ChunkView&, void*) = &costly) {
    jage::jobs::start(workers);
    PhaseRun out;
    {
        e::World w;
        w.set_phase_execution(x);
        w.set_dispatch_cost_ns(dispatch_ns);
        w.set_phase_clock(clock);
        for (std::size_t i = 0; i < rows; ++i) (void)w.create<Health, Position, Velocity>();  // about 580 rows per chunk
        e::QueryDesc d;
        d.all = {e::type_id<Health>()};
        e::Query q(w, d);
        std::vector<e::SystemDesc> systems{{"costly", "test", &q, {e::type_id<Health>()}, fn, &iters, {}}};
        for (int k = 0; k < phases; ++k) {
            w.advance_tick();
            e::run_systems(w, systems);
            w.playback();
        }
        out.hash = e::world_hash(w);
        out.stats = w.phase_stats();
        out.ns_per_row = systems[0].ns_per_row;
    }
    jage::jobs::stop();
    return out;
}
}  // namespace

// A phase gives the same bits inline or on the pool; Auto runs a light phase inline once measured (the model clock makes the measurement exact).
JAGE_TEST(systems, phases_run_inline_or_on_the_pool_with_the_same_result) {
    // the same world hash after 6 phases with records from every chunk, on any path and workers, under the platform clock
    const PhaseRun inline_run = run_phases(4, e::PhaseExecution::Inline, 3000, 4, 6, e::kDefaultDispatchCostNs, nullptr);
    JAGE_CHECK(inline_run.stats.inline_phases == 6 && inline_run.stats.parallel_phases == 0 && inline_run.ns_per_row > 0);
    for (const unsigned workers : {1u, 2u, 4u, 0u}) {
        const PhaseRun pool_run = run_phases(workers, e::PhaseExecution::Parallel, 3000, 4, 6, e::kDefaultDispatchCostNs, nullptr);
        JAGE_CHECK(pool_run.hash == inline_run.hash && pool_run.stats.parallel_phases == 6 && pool_run.stats.inline_phases == 0);
        const PhaseRun auto_run = run_phases(workers, e::PhaseExecution::Auto, 3000, 4, 6, e::kDefaultDispatchCostNs, nullptr);
        JAGE_CHECK(auto_run.hash == inline_run.hash && auto_run.stats.inline_phases + auto_run.stats.parallel_phases == 6);
    }
    // the model clock: a phase measures the model time of its rows, the same on every path
    const PhaseRun modelled = run_phases(4, e::PhaseExecution::Inline, 3000, 4, 6);
    JAGE_CHECK(modelled.hash == inline_run.hash && modelled.ns_per_row == 4.0f);
    const PhaseRun on_pool = run_phases(4, e::PhaseExecution::Parallel, 3000, 4, 6);
    JAGE_CHECK(on_pool.hash == inline_run.hash && on_pool.ns_per_row == 4.0f);
    // Auto, light: the first phase measures on the pool, the next run inline (12 us of work against the dispatch cost of 50 us)
    const PhaseRun light = run_phases(4, e::PhaseExecution::Auto, 3000, 4, 6);
    JAGE_CHECK(light.hash == inline_run.hash && light.stats.parallel_phases == 1 && light.stats.inline_phases == 5 && light.ns_per_row == 4.0f);
    // a host that is slow in wall time decides nothing: the same counts when every chunk call really takes a millisecond
    const PhaseRun slow = run_phases(4, e::PhaseExecution::Auto, 3000, 4, 6, e::kDefaultDispatchCostNs, &model_clock, &slow_host);
    JAGE_CHECK(slow.hash == inline_run.hash && slow.stats.parallel_phases == 1 && slow.stats.inline_phases == 5 && slow.ns_per_row == 4.0f);
    // Auto, a system with no chunks counts as measured with no work, so the phase goes inline
    {
        jage::jobs::start(4);
        {
            e::World w;
            JAGE_CHECK(w.phase_clock() == nullptr);
            w.set_phase_clock(&model_clock);
            JAGE_CHECK(w.phase_clock() == &model_clock);
            for (int i = 0; i < 3000; ++i) (void)w.create<Health, Position, Velocity>();
            e::QueryDesc hd;
            hd.all = {e::type_id<Health>()};
            e::QueryDesc nd;
            nd.all = {e::type_id<Dead>()};
            e::Query hq(w, hd), none_q(w, nd);
            std::uint32_t iters = 1;
            std::vector<e::SystemDesc> systems{{"costly", "test", &hq, {e::type_id<Health>()}, &costly, &iters, {}},
                                               {"nothing", "test", &none_q, {e::type_id<Dead>()}, &costly, &iters, {}}};
            for (int k = 0; k < 8; ++k) { w.advance_tick(); e::run_systems(w, systems); w.playback(); }
            JAGE_CHECK(w.phase_stats().parallel_phases == 1 && w.phase_stats().inline_phases == 7 && systems[1].ns_per_row == 0.0f);
        }
        jage::jobs::stop();
    }
    // Auto, one worker or one chunk: inline from the first phase
    JAGE_CHECK(run_phases(1, e::PhaseExecution::Auto, 3000, 1, 3).stats.inline_phases == 3);
    JAGE_CHECK(run_phases(4, e::PhaseExecution::Auto, 100, 1, 3).stats.inline_phases == 3);
    // Auto, heavy: 2 ms of work over 9 chunks stays on the pool after its first measurement
    const PhaseRun heavy = run_phases(4, e::PhaseExecution::Auto, 5000, 400, 4);
    JAGE_CHECK(heavy.stats.parallel_phases == 4 && heavy.stats.inline_phases == 0 && heavy.ns_per_row == 400.0f);
    // the same work against a dispatch cost of one second: the measurement on the pool, then inline
    const PhaseRun dear = run_phases(4, e::PhaseExecution::Auto, 3000, 400, 4, 1'000'000'000);
    JAGE_CHECK(dear.stats.parallel_phases == 1 && dear.stats.inline_phases == 3);
    // without a pool every phase runs on the caller, whatever the setting
    PhaseRun none;
    {
        e::World w;
        w.set_phase_execution(e::PhaseExecution::Parallel);
        e::QueryDesc d;
        d.all = {e::type_id<Health>()};
        for (int i = 0; i < 3000; ++i) (void)w.create<Health, Position, Velocity>();
        e::Query q(w, d);
        std::uint32_t iters = 4;
        std::vector<e::SystemDesc> systems{{"costly", "test", &q, {e::type_id<Health>()}, &costly, &iters, {}}};
        for (int k = 0; k < 6; ++k) { w.advance_tick(); e::run_systems(w, systems); w.playback(); }
        none.hash = e::world_hash(w);
        JAGE_CHECK(w.phase_stats().inline_phases == 6);
    }
    JAGE_CHECK(none.hash == inline_run.hash);
    // the names the CLI and the editor parse
    e::PhaseExecution m = e::PhaseExecution::Auto;
    JAGE_CHECK(e::parse_phase_execution("inline", m) && m == e::PhaseExecution::Inline && e::parse_phase_execution("parallel", m) && m == e::PhaseExecution::Parallel);
    JAGE_CHECK(e::parse_phase_execution("auto", m) && m == e::PhaseExecution::Auto && !e::parse_phase_execution("fast", m));
}

// A first measurement stretched by a stalled worker costs one more phase on the pool, not a dozen.
JAGE_TEST(systems, a_stalled_first_measurement_leaves_the_pool_within_two_phases) {
    // a 500 ms stall of model time against a dispatch cost of 100 ms
    Stalling user;
    user.stall_ns = 500'000'000;
    jage::jobs::start(4);
    {
        e::World w;
        w.set_phase_clock(&model_clock);
        w.set_dispatch_cost_ns(100'000'000);
        for (int i = 0; i < 3000; ++i) (void)w.create<Health, Position, Velocity>();
        e::QueryDesc d;
        d.all = {e::type_id<Health>()};
        e::Query q(w, d);
        std::vector<e::SystemDesc> systems{{"stalling", "test", &q, {e::type_id<Health>()}, &stalling, &user, {}}};
        w.advance_tick();
        e::run_systems(w, systems);
        w.playback();
        // the stall sits in the first figure: 500 ms over 3000 rows is far above 1 ns of work per row
        JAGE_CHECK(systems[0].ns_per_row > 160'000.0f);
        for (int k = 1; k < 3; ++k) { w.advance_tick(); e::run_systems(w, systems); w.playback(); }
        // the stalled phase and the next run on the pool, then the third phase is inline
        JAGE_CHECK(w.phase_stats().parallel_phases == 2 && w.phase_stats().inline_phases == 1);
        JAGE_CHECK(systems[0].ns_per_row == 1.0f);
    }
    jage::jobs::stop();
}

JAGE_TEST(identity, worlds_and_chunks_carry_never_reused_ids) {
    // a world built in the storage of a destroyed one has another id, whatever its addresses and ticks are
    alignas(e::World) unsigned char storage[sizeof(e::World)];
    std::vector<std::uint64_t> world_ids;
    std::vector<std::uint64_t> first_chunks;
    for (int round = 0; round < 3; ++round) {
        e::World* w = new (storage) e::World;
        (void)w->create<Position>();
        e::Query q(*w, e::QueryDesc{{e::type_id<Position>()}, {}, {}, {}, false});
        JAGE_CHECK(q.chunks().size() == 1);
        world_ids.push_back(w->id());
        first_chunks.push_back(q.chunks()[0].chunk_serial());
        w->~World();
    }
    for (std::size_t i = 0; i < world_ids.size(); ++i) {
        JAGE_CHECK(world_ids[i] != 0 && first_chunks[i] != 0);
        for (std::size_t j = i + 1; j < world_ids.size(); ++j) JAGE_CHECK(world_ids[i] != world_ids[j] && first_chunks[i] != first_chunks[j]);
    }
    e::World a, b;
    JAGE_CHECK(a.id() != b.id());
    // a chunk popped when its last row leaves and allocated again at the same index gets a new serial
    e::World w;
    std::vector<e::Entity> ents;
    (void)w.create<Position>();
    const std::uint32_t capacity = w.archetypes()[0]->capacity();
    for (std::uint32_t i = 0; i < capacity; ++i) ents.push_back(w.create<Position>());
    e::Query q(w, e::QueryDesc{{e::type_id<Position>()}, {}, {}, {}, false});
    JAGE_CHECK(q.chunks().size() == 2);
    const std::uint64_t second = q.chunks()[1].chunk_serial();
    JAGE_CHECK(second != q.chunks()[0].chunk_serial());
    w.destroy(ents.back());
    ents.pop_back();
    JAGE_CHECK(w.archetypes()[0]->chunk_count() == 1);
    ents.push_back(w.create<Position>());
    JAGE_CHECK(w.archetypes()[0]->chunk_count() == 2 && q.chunks().size() == 2 && q.chunks()[1].chunk_index == 1 && q.chunks()[1].chunk_serial() != second);
    // the serial of a chunk stays while it lives
    const std::uint64_t kept = q.chunks()[0].chunk_serial();
    w.advance_tick();
    JAGE_CHECK(q.chunks()[0].chunk_serial() == kept);
}

namespace {
std::vector<std::pair<const e::World*, std::size_t>> g_destroyed;
void note_destroyed(e::World& w) { g_destroyed.emplace_back(&w, w.entity_count()); }
}  // namespace

// Acceptance: a subsystem that keeps state by a world's address drops it in a hook the destructor runs first.
JAGE_TEST(identity, a_world_destroy_hook_runs_once_per_world_before_its_entities_go) {
    e::on_world_destroy(&note_destroyed);
    e::on_world_destroy(&note_destroyed);
    g_destroyed.clear();
    e::World* a = new e::World;
    (void)a->create<Position>();
    (void)a->create<Position>();
    const e::World* a_at = a;
    delete a;
    e::World* b = new e::World;
    const e::World* b_at = b;
    delete b;
    JAGE_CHECK(g_destroyed.size() == 2);
    JAGE_CHECK(g_destroyed[0].first == a_at && g_destroyed[0].second == 2);
    JAGE_CHECK(g_destroyed[1].first == b_at && g_destroyed[1].second == 0);
}

// Bug: a hook the full table refused was an Error, which static initialisation never showed. A second process registers one too many.
JAGE_TEST(hook_table_full, a_hook_past_the_table_is_fatal) {
    jage::platform::ProcessResult r;
    const std::string_view args[] = {"hook-table-full"};
    JAGE_CHECK(jage::platform::run_process(jage::platform::ProgramClass::Engine, jage::platform::executable_path(), args, r));
    JAGE_CHECK(r.exit_code != 0 && r.stdout_text.find("no abort") == std::string::npos);
    JAGE_CHECK(r.stderr_text.find("fatal: on_world_destroy: no room for another hook") != std::string::npos);
}

JAGE_TEST(identity, set_enabled_stamps_the_chunk_enabled_version) {
    e::World w;
    const e::Entity a = w.create<Position>();
    (void)w.create<Position>();
    e::Query q(w, e::QueryDesc{{e::type_id<Position>()}, {}, {}, {}, true});
    const std::uint32_t created = q.chunks()[0].enabled_version();
    w.advance_tick();
    w.get<Position>(a)->v = {1, 2, 3};
    JAGE_CHECK(q.chunks()[0].enabled_version() == created);  // a column write is no enable change
    w.set_enabled(a, false);
    JAGE_CHECK(q.chunks()[0].enabled_version() == w.tick() && w.tick() != created);
    w.advance_tick();
    w.set_enabled(a, true);
    JAGE_CHECK(q.chunks()[0].enabled_version() == w.tick());
}

struct HiddenInTemplate { std::uint8_t pad = 0; };
JAGE_COMPONENT(HiddenInTemplate, 1) { JAGE_FIELD(pad); }

// a template's hidden entity (a prefab's disabled variant) instantiates disabled, without the marker
JAGE_TEST(hierarchy, a_hidden_template_entity_instantiates_disabled) {
    e::mark_prefab_disabled_component(e::type_id<HiddenInTemplate>());
    e::World w;
    const e::Entity shown = w.create<Position>(), hidden = w.create<Position, HiddenInTemplate>();
    const e::Entity a = w.instantiate(shown), b = w.instantiate(hidden);
    JAGE_CHECK(w.enabled(a) && !w.enabled(b) && !w.has<HiddenInTemplate>(b) && w.has<Position>(b));
}
