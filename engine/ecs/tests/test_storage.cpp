#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/test/test.hpp"

namespace e = jage::ecs;
namespace s = jage::schema;

struct StoragePos { s::Vec3 v{}; };
struct StorageTag { std::uint32_t id = 0; };
struct StorageBag { s::Buffer<std::int32_t> items{}; std::uint32_t tag = 0; };

JAGE_COMPONENT(StoragePos, 1) { b.internal(); JAGE_FIELD(v); }
JAGE_COMPONENT(StorageTag, 1) { b.internal(); JAGE_FIELD(id); }
JAGE_COMPONENT(StorageBag, 1) { b.internal(); JAGE_FIELD(items); JAGE_FIELD(tag); }
struct StorageAtLimit { float v[4088] = {}; };
struct StorageOneOver { float v[4089] = {}; };
struct StorageBig { float v[5120] = {}; };
JAGE_COMPONENT(StorageAtLimit, 1) { b.internal(); JAGE_FIELD(v); }
JAGE_COMPONENT(StorageOneOver, 1) { b.internal(); JAGE_FIELD(v); }
JAGE_COMPONENT(StorageBig, 1) { b.internal(); JAGE_FIELD(v); }
static_assert(sizeof(StorageAtLimit) == e::max_row_bytes(1) && sizeof(StorageBig) == 20 * 1024);

namespace {

const e::Archetype& archetype_of(const e::World& w, e::TypeId t) {
    for (const auto& a : w.archetypes())
        if (a->has(t)) return *a;
    return *w.archetypes()[0];
}

bool adjacent(const e::Archetype& a) {
    for (std::uint32_t c = 0; c < a.chunk_count(); ++c)
        if (!a.chunk_owned(c) || a.chunk_data(c) != a.chunk_data(0) + static_cast<std::size_t>(c) * e::kChunkSize) return false;
    return true;
}

}  // namespace

JAGE_TEST(storage, chunks_are_committed_slots_of_one_reservation_that_never_moves) {
    e::World w;
    std::vector<e::Entity> ents;
    ents.push_back(w.create<StoragePos, StorageTag>());
    const e::Archetype& a = archetype_of(w, e::type_id<StoragePos>());
    const std::uint8_t* first = a.chunk_data(0);
    for (int i = 1; i < 20000; ++i) ents.push_back(w.create<StoragePos, StorageTag>());
    for (int i = 0; i < 20000; ++i) {
        w.get<StoragePos>(ents[static_cast<std::size_t>(i)])->v = {static_cast<float>(i), 0, 0};
        w.get<StorageTag>(ents[static_cast<std::size_t>(i)])->id = static_cast<std::uint32_t>(i);
    }
    JAGE_CHECK(a.chunk_count() >= 16 && adjacent(a) && a.chunk_data(0) == first);
    JAGE_CHECK(a.slab_chunks() == e::kReservedSlots && a.committed_slots() == a.chunk_count());
    bool same = true;
    for (int i = 0; i < 20000; ++i)
        same = same && w.get_read<StoragePos>(ents[static_cast<std::size_t>(i)])->v.x == static_cast<float>(i) &&
               w.get_read<StorageTag>(ents[static_cast<std::size_t>(i)])->id == static_cast<std::uint32_t>(i);
    JAGE_CHECK(same);
}

JAGE_TEST(storage, the_archetypes_of_a_32_bit_game_leave_its_address_space_to_the_driver) {
    constexpr std::uint64_t archetypes = 400;  // of all worlds of a game, the renderer's among them
    JAGE_CHECK(archetypes * e::reserved_slots(4) * e::kChunkSize <= std::uint64_t{128} << 20);
    JAGE_CHECK(e::reserved_slots(8) * e::kChunkSize == std::size_t{256} << 20 && e::kReservedSlots == e::reserved_slots(sizeof(void*)));
}

JAGE_TEST(storage, values_with_buffers_move_through_the_schema) {
    e::World w;
    std::vector<e::Entity> ents;
    for (int i = 0; i < 3000; ++i) {
        ents.push_back(w.create<StorageBag>());
        auto* bag = w.get<StorageBag>(ents.back());
        bag->items = {i, i + 1, i + 2};
        bag->tag = static_cast<std::uint32_t>(i);
    }
    const e::Archetype& a = archetype_of(w, e::type_id<StorageBag>());
    JAGE_CHECK(a.chunk_count() > 4 && adjacent(a) && !a.trivial());
    bool same = true;
    for (int i = 0; i < 3000; ++i) {
        const StorageBag* bag = w.get_read<StorageBag>(ents[static_cast<std::size_t>(i)]);
        same = same && bag->items.size() == 3 && bag->items[2] == i + 2 && bag->tag == static_cast<std::uint32_t>(i);
    }
    JAGE_CHECK(same);
    for (const e::Entity x : ents) w.destroy(x);
    JAGE_CHECK(w.entity_count() == 0);
}

JAGE_TEST(storage, a_pin_keeps_the_slab_after_the_world_is_gone) {
    std::shared_ptr<const void> pin;
    const std::uint8_t* bytes = nullptr;
    std::size_t offset = 0;
    {
        e::World w;
        for (int i = 0; i < 100; ++i) w.get<StoragePos>(w.create<StoragePos>())->v = {7, 8, 9};
        const e::Archetype& a = archetype_of(w, e::type_id<StoragePos>());
        pin = a.chunk_storage(0);
        bytes = a.chunk_data(0);
        offset = a.columns()[0].offset;
    }
    float x = 0;
    std::memcpy(&x, bytes + offset, sizeof x);
    JAGE_CHECK(x == 7.0f);
}

JAGE_TEST(storage, vacated_rows_are_zero) {
    e::World w;
    std::vector<e::Entity> ents;
    for (int i = 0; i < 50; ++i) {
        ents.push_back(w.create<StoragePos>());
        w.get<StoragePos>(ents.back())->v = {1, 2, 3};
    }
    for (int i = 0; i < 20; ++i) w.destroy(ents[static_cast<std::size_t>(i * 2)]);
    const e::Archetype& a = archetype_of(w, e::type_id<StoragePos>());
    const std::uint8_t* column = a.chunk_data(0) + a.columns()[0].offset;
    bool zero = true, live = true;
    for (std::uint32_t r = 0; r < a.capacity(); ++r) {
        StoragePos p;
        std::memcpy(&p, column + r * sizeof(StoragePos), sizeof p);
        if (r < a.chunk_rows(0)) live = live && p.v.x == 1 && p.v.z == 3;
        else zero = zero && p.v.x == 0 && p.v.y == 0 && p.v.z == 0;
    }
    JAGE_CHECK(a.chunk_rows(0) == 30 && live && zero);
}

JAGE_TEST(storage, a_20_kib_component_is_refused_and_the_entity_is_unchanged) {
    e::World w;
    const e::Entity keep = w.create<StoragePos, StorageTag>();
    w.get<StoragePos>(keep)->v = {1, 2, 3};
    const std::size_t archetypes = w.archetype_count();
    const std::uint64_t before = e::world_hash(w);
    jage::core::ThreadErrorScope errors;
    JAGE_CHECK(!w.add(keep, e::type_id<StorageBig>()));
    JAGE_CHECK(errors.errors() == 1 && errors.first_subsystem() == "ecs");
    JAGE_CHECK(!w.has<StorageBig>(keep) && w.get_read<StoragePos>(keep)->v.z == 3);
    JAGE_CHECK(w.archetype_count() == archetypes && w.entity_count() == 1 && e::world_hash(w) == before);
    // a row at the limit still works, one byte over is refused
    e::World limit;
    jage::core::ThreadErrorScope limit_errors;
    const e::Entity x = limit.create<StorageAtLimit>();
    limit.get<StorageAtLimit>(x)->v[4087] = 5.0f;
    JAGE_CHECK(limit.alive(x) && limit.get_read<StorageAtLimit>(x)->v[4087] == 5.0f && archetype_of(limit, e::type_id<StorageAtLimit>()).capacity() == 1 && limit_errors.errors() == 0);
    JAGE_CHECK(!limit.create<StorageOneOver>().valid() && limit_errors.errors() == 1);
}

// A new row goes into the lowest chunk with a free row and trailing empty chunks go: churn keeps the chunk count bounded.
JAGE_TEST(storage, emptied_chunks_fill_again_and_trailing_ones_go) {
    e::World w;
    std::vector<e::Entity> ents;
    for (int i = 0; i < 4000; ++i) ents.push_back(w.create<StoragePos>());
    const e::Archetype& a = archetype_of(w, e::type_id<StoragePos>());
    const std::uint32_t chunks = a.chunk_count();
    // the first chunk empties; the next creates fill it before any new chunk
    for (std::uint32_t r = 0; r < a.capacity(); ++r) w.destroy(ents[r]);
    JAGE_CHECK(a.chunk_rows(0) == 0 && a.chunk_count() == chunks);
    for (std::uint32_t r = 0; r < a.capacity(); ++r) ents[r] = w.create<StoragePos>();
    JAGE_CHECK(a.chunk_rows(0) == a.capacity() && a.chunk_count() == chunks);
    // spawn and despawn churn with long-lived rows in every chunk: no growth
    for (int round = 0; round < 50; ++round) {
        for (std::size_t i = static_cast<std::size_t>(round % 2); i < ents.size(); i += 2) w.destroy(ents[i]);
        for (std::size_t i = static_cast<std::size_t>(round % 2); i < ents.size(); i += 2) ents[i] = w.create<StoragePos>();
    }
    JAGE_CHECK(a.chunk_count() == chunks && w.entity_count() == 4000);
    // every row but the first chunk's leaves: the trailing chunks go
    std::vector<e::Entity> keep;
    for (std::uint32_t r = 0; r < a.chunk_rows(0); ++r) keep.push_back(a.entity_at(0, r));
    for (const e::Entity x : ents) if (std::find(keep.begin(), keep.end(), x) == keep.end()) w.destroy(x);
    JAGE_CHECK(a.chunk_count() == 1 && a.chunk_rows(0) == a.capacity());
}

// Streamed cells leave and come back one after another while the others stay: their chunks are taken again, none is added.
JAGE_TEST(storage, a_baked_load_takes_the_chunks_that_emptied) {
    e::World source;
    for (int i = 0; i < 40; ++i) source.get<StoragePos>(source.create<StoragePos>())->v.x = static_cast<float>(i);
    const std::vector<std::uint8_t> bytes = e::bake(source);
    e::World w;
    std::vector<std::vector<e::Entity>> cells(3);
    for (auto& cell : cells) JAGE_CHECK(e::load_baked(w, bytes, &cell) && cell.size() == 40);
    const e::Archetype& a = archetype_of(w, e::type_id<StoragePos>());
    e::Query q(w, e::QueryDesc{{e::type_id<StoragePos>()}, {}, {}, {}, false});
    std::vector<std::uint64_t> serials;
    bool same = true;
    for (int round = 0; round < 60; ++round) {
        std::vector<e::Entity>& cell = cells[static_cast<std::size_t>(round % 3)];
        for (const e::Entity x : cell) w.destroy(x);
        cell.clear();
        JAGE_CHECK(e::load_baked(w, bytes, &cell) && cell.size() == 40);
        for (std::size_t i = 0; i < cell.size(); ++i) same = same && w.get_read<StoragePos>(cell[i])->v.x == static_cast<float>(i);
        // a chunk that holds other rows is another chunk to a cache of derived data
        std::uint64_t newest = 0;
        for (e::ChunkView& v : q.chunks()) newest = std::max(newest, v.chunk_serial());
        same = same && std::find(serials.begin(), serials.end(), newest) == serials.end();
        serials.push_back(newest);
    }
    JAGE_CHECK(same && w.entity_count() == 120);
    JAGE_CHECK(a.chunk_count() == 3 && a.committed_slots() == 3 && a.mapped_chunks() == 3);
    // a create fills the first of them and every row leaves again
    const e::Entity x = w.create<StoragePos>();
    JAGE_CHECK(a.chunk_count() == 3 && a.chunk_rows(0) == 41 && a.mapped_chunks() == 2 && w.get_read<StoragePos>(x)->v.x == 0);
    for (const auto& cell : cells) for (const e::Entity y : cell) w.destroy(y);
    JAGE_CHECK(a.entity_count() == 1);
}

// Every change of rows raises the world's count; a query names the change that moved its own rows and none that did not.
JAGE_TEST(storage, a_query_names_what_moved_its_rows) {
    e::World w;
    const e::Entity a = w.create<StoragePos>(), b = w.create<StoragePos>();
    e::Query all(w, e::QueryDesc{{e::type_id<StoragePos>()}, {}, {}, {}, false});
    e::RowChange out;
    std::uint64_t since = w.row_changes();
    JAGE_CHECK(!all.rows_changed(since, out));
    (void)w.create<StorageBag>();
    w.get<StoragePos>(a)->v = {1, 2, 3};
    JAGE_CHECK(w.row_changes() != since && !all.rows_changed(since, out));
    const auto named = [&](e::RowChangeKind kind, e::TypeId type, e::Entity entity) {
        const bool yes = all.rows_changed(since, out) && out.kind == kind && out.type == type && out.entity == entity;
        since = w.row_changes();
        return yes && !all.rows_changed(since, out);
    };
    const e::TypeId tag = e::type_id<StorageTag>();
    JAGE_CHECK(w.add(a, tag) && named(e::RowChangeKind::Add, tag, a));
    w.remove(a, tag);
    JAGE_CHECK(named(e::RowChangeKind::Remove, tag, a));
    const e::Entity c = w.create<StoragePos>();
    JAGE_CHECK(named(e::RowChangeKind::Create, 0, c));
    const e::Entity d = w.instantiate(b);
    JAGE_CHECK(d.valid() && all.rows_changed(since, out) && out.kind == e::RowChangeKind::Instantiate);
    since = w.row_changes();
    w.destroy(b);
    JAGE_CHECK(named(e::RowChangeKind::Destroy, 0, b));
    // a query that empties whole archetypes counts as every other destroy does, for the write counts too
    w.arm_writes();
    const std::uint64_t writes = w.writes(e::type_id<StoragePos>());
    JAGE_CHECK(all.destroy_entities() == 3 && all.rows_changed(since, out) && out.kind == e::RowChangeKind::Destroy);
    JAGE_CHECK(w.writes(e::type_id<StoragePos>()) != writes);
}
