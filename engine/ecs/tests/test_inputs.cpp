#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/test/test.hpp"

namespace e = jage::ecs;
namespace s = jage::schema;

struct InBody { s::Vec3 p{}; s::Vec3 v{}; };
JAGE_COMPONENT(InBody, 1) { JAGE_FIELD(p); JAGE_FIELD(v); }
struct InPadded {
    std::uint8_t flag = 0;  // 7 bytes of padding follow
    double value = 0;
    s::EntityRef target{};
};
JAGE_COMPONENT(InPadded, 1) { JAGE_FIELD(flag); JAGE_FIELD(value); JAGE_FIELD(target); }
struct InCargo {
    s::Buffer<std::int32_t> items{};
    s::StringId label{};
    s::Buffer<s::StringId> tags{};
};
JAGE_COMPONENT(InCargo, 1) { JAGE_FIELD(items); JAGE_FIELD(label); JAGE_FIELD(tags); }
struct InTag {};
JAGE_COMPONENT(InTag, 1) {}
struct InGroup { std::uint32_t g = 0; };
JAGE_COMPONENT(InGroup, 1) { JAGE_FIELD(g); }
constexpr e::TypeId kUnregistered = 0x5EED0000BAD0F00DULL;  // names no registered type

namespace {

class Pool {
public:
    explicit Pool(unsigned workers) : was_(jage::jobs::started()), previous_(jage::jobs::worker_count()) {
        if (was_) jage::jobs::stop();
        jage::jobs::start(workers);
    }
    ~Pool() {
        jage::jobs::stop();
        if (was_) jage::jobs::start(previous_);
    }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;
private:
    bool was_;
    unsigned previous_;
};

std::vector<e::Entity> populate(e::World& w) {
    std::vector<e::Entity> bodies;
    for (int i = 0; i < 400; ++i) {
        const e::Entity x = w.create<InBody, InPadded>();
        w.get<InBody>(x)->p.x = static_cast<float>(i);
        bodies.push_back(x);
    }
    for (int i = 0; i < 6; ++i) {
        const e::Entity c = w.create<InCargo>();
        w.get<InCargo>(c)->items.push_back(i);
    }
    return bodies;
}

void record_host_inputs(e::World& w, const std::vector<e::Entity>& bodies) {
    e::CommandBuffer& cb = w.commands();
    const e::Entity ph = cb.create<InBody, InCargo>();
    InCargo cargo;
    cargo.items = {5, 6, 7};
    cargo.label = s::intern("input-cargo");
    cargo.tags.push_back(s::intern("input-tag"));
    cb.set(ph, cargo);
    cb.set(ph, InBody{{1, 2, 3}, {4, 5, 6}});
    cb.add(ph, e::type_id<InTag>());
    InPadded padded;
    std::memset(&padded, 0xCD, sizeof padded);  // padding bytes of a caller's temporary are not part of the input
    padded.flag = 9;
    padded.value = 2.5;
    padded.target = s::EntityRef{bodies[3].id()};
    cb.set(bodies[10], padded);
    cb.destroy(bodies[11]);
    cb.set_enabled(bodies[12], false);
    cb.set_shared(bodies[13], e::SharedValue{e::type_id<InGroup>(), 3});
    cb.add(bodies[14], e::type_id<InTag>());
    (void)cb.create();
    w.command_barrier();
    cb.remove(bodies[14], e::type_id<InTag>());
    cb.set(bodies[15], InBody{{-1, -2, -3}, {}});
}

std::shared_ptr<const e::Snapshot> snapshot_of(const e::World& w) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(e::capture(w, bytes, error));
    std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    return snap;
}

void record_from_chunks(e::World& w, e::ChunkView& v, void*) {
    e::CommandBuffer& cb = w.commands();
    const auto ents = v.entities();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        if (r % 3 == 0) {
            const e::Entity made = cb.create<InBody, InCargo>();
            cb.set(made, InCargo{{static_cast<std::int32_t>(r)}, s::intern("worker"), {}});
        } else if (r % 7 == 0) {
            cb.destroy(ents[r]);
        } else if (r % 5 == 0) {
            cb.set_enabled(ents[r], false);
        }
    }
}

}  // namespace

JAGE_TEST(inputs, host_records_round_trip_and_play_back_identically) {
    e::World a;
    const std::vector<e::Entity> bodies = populate(a);
    const std::shared_ptr<const e::Snapshot> before = snapshot_of(a);
    record_host_inputs(a, bodies);
    e::CommandLogWriter writer;
    std::vector<std::uint8_t> entry, tables;
    std::string error;
    JAGE_CHECK(writer.append(a, entry, error));
    writer.write_tables(tables);
    std::printf("    %zu pending commands: entry %zu bytes, tables %zu bytes\n", a.pending_command_count(), entry.size(), tables.size());
    e::CommandLogReader reader;
    JAGE_CHECK(reader.read_tables(tables, error));
    JAGE_CHECK(reader.check(entry, error));
    e::World b;
    JAGE_CHECK(e::restore(b, *before, error));
    b.commands().destroy(bodies[0]);  // a host record of the replaying world: replaced, not added
    JAGE_CHECK(reader.apply(b, entry, error));
    JAGE_CHECK(b.pending_command_count() == a.pending_command_count());
    JAGE_CHECK(e::world_hash(b) == e::world_hash(a));
    e::CommandLogWriter again;
    std::vector<std::uint8_t> entry2;
    JAGE_CHECK(again.append(b, entry2, error) && entry2 == entry);
    a.playback();
    b.playback();
    JAGE_CHECK(e::world_hash(b) == e::world_hash(a) && b.entity_count() == a.entity_count());
    // nothing pending: a tiny entry that clears what a world holds
    std::vector<std::uint8_t> empty;
    JAGE_CHECK(writer.append(a, empty, error) && empty.size() == 3);
    b.commands().destroy(bodies[1]);
    JAGE_CHECK(reader.apply(b, empty, error) && b.pending_command_count() == 0);
    b.commands().destroy(bodies[1]);
    e::discard_commands(b);
    JAGE_CHECK(b.pending_command_count() == 0);
}

JAGE_TEST(inputs, worker_records_encode_to_the_same_bytes) {
    std::vector<std::uint8_t> reference;
    std::uint64_t played = 0;
    struct Mode { unsigned workers; e::PhaseExecution execution; };
    for (const Mode m : {Mode{1, e::PhaseExecution::Inline}, Mode{2, e::PhaseExecution::Parallel}, Mode{4, e::PhaseExecution::Parallel}, Mode{0, e::PhaseExecution::Parallel}}) {
        const Pool pool(m.workers);
        e::World w;
        w.set_phase_execution(m.execution);
        (void)populate(w);
        const std::shared_ptr<const e::Snapshot> before = snapshot_of(w);
        w.commands().destroy(e::Entity{5, 1});
        e::QueryDesc d;
        d.all = {e::type_id<InBody>()};
        e::Query q(w, d);
        std::vector<e::SystemDesc> systems{e::SystemDesc{"input-recorder", "test", &q, {}, &record_from_chunks, nullptr, {}}};
        e::run_systems(w, systems);
        JAGE_CHECK(w.pending_command_count() > 100);
        e::CommandLogWriter writer;
        std::vector<std::uint8_t> entry, tables;
        std::string error;
        JAGE_CHECK(writer.append(w, entry, error));
        writer.write_tables(tables);
        e::CommandLogReader reader;
        e::World r;
        JAGE_CHECK(reader.read_tables(tables, error) && e::restore(r, *before, error) && reader.apply(r, entry, error));
        JAGE_CHECK(e::world_hash(r) == e::world_hash(w));
        w.playback();
        r.playback();
        JAGE_CHECK(e::world_hash(r) == e::world_hash(w));
        if (reference.empty()) { reference = entry; played = e::world_hash(w); continue; }
        JAGE_CHECK(entry == reference && e::world_hash(w) == played);
    }
}

JAGE_TEST(inputs, refusals) {
    e::World w;
    const std::vector<e::Entity> bodies = populate(w);
    std::string error;
    e::CommandLogWriter writer;
    std::vector<std::uint8_t> entry;
    w.commands().set(bodies[0], kUnregistered, &bodies, sizeof(std::uint32_t));
    JAGE_CHECK(!writer.append(w, entry, error) && error.find("not registered") != std::string::npos && entry.empty());
    e::discard_commands(w);
    w.commands().add(bodies[0], kUnregistered);
    JAGE_CHECK(!writer.append(w, entry, error) && entry.empty());
    e::discard_commands(w);
    {
        e::CommandScope scope(w, 1, 2);
        JAGE_CHECK(!writer.append(w, entry, error) && error.find("CommandScope") != std::string::npos);
    }
    record_host_inputs(w, bodies);
    JAGE_CHECK(writer.append(w, entry, error));
    std::vector<std::uint8_t> tables;
    writer.write_tables(tables);
    e::CommandLogReader reader;
    // another version of the first type (u32 count, then u64 hash, u32 version)
    std::vector<std::uint8_t> bumped = tables;
    bumped[12] ^= 0x01;
    JAGE_CHECK(!reader.read_tables(bumped, error) && error.find("differs from this build") != std::string::npos);
    // bytes after the texts
    std::vector<std::uint8_t> extended = tables;
    extended.push_back(0);
    JAGE_CHECK(!reader.read_tables(extended, error) && error.find("after their end") != std::string::npos);
    std::vector<std::uint8_t> renamed = tables;
    renamed[29] ^= 0x20;  // a letter of the first type's name: its hash is no longer its name's
    JAGE_CHECK(!reader.read_tables(renamed, error));
    // tables without types: the entry's type indices are outside them
    std::vector<std::uint8_t> no_types(8, 0);
    JAGE_CHECK(reader.read_tables(no_types, error));
    JAGE_CHECK(!reader.check(entry, error) && error.find("outside the tables") != std::string::npos);
    JAGE_CHECK(reader.read_tables(tables, error) && reader.check(entry, error));
    // a scope open on the target world
    e::World r;
    {
        e::CommandScope scope(r, 1, 2);
        JAGE_CHECK(!reader.apply(r, entry, error) && r.pending_command_count() == 0);
    }
}

JAGE_TEST(inputs, truncated_and_flipped_entries) {
    e::World w;
    const std::vector<e::Entity> bodies = populate(w);
    const std::shared_ptr<const e::Snapshot> before = snapshot_of(w);
    record_host_inputs(w, bodies);
    e::CommandLogWriter writer;
    std::vector<std::uint8_t> entry, tables;
    std::string error;
    JAGE_CHECK(writer.append(w, entry, error));
    writer.write_tables(tables);
    e::CommandLogReader reader;
    JAGE_CHECK(reader.read_tables(tables, error));
    for (std::size_t n = 0; n < entry.size(); ++n) {
        const std::vector<std::uint8_t> cut(entry.begin(), entry.begin() + static_cast<std::ptrdiff_t>(n));
        if (reader.check(cut, error)) std::printf("    a cut at %zu was accepted\n", n);
        JAGE_CHECK(!reader.check(cut, error));
    }
    std::size_t refused = 0, applied = 0;
    const std::uint64_t errors_before = jage::core::diagnostic_counts().error;
    for (std::size_t i = 0; i < entry.size(); ++i)
        for (const std::uint8_t pattern : {std::uint8_t{0x01}, std::uint8_t{0x80}, std::uint8_t{0xFF}}) {
            std::vector<std::uint8_t> bad = entry;
            bad[i] ^= pattern;
            e::World r;
            JAGE_CHECK(e::restore(r, *before, error));
            r.commands().destroy(bodies[2]);
            if (!reader.apply(r, bad, error)) {
                JAGE_CHECK(!error.empty() && r.pending_command_count() == 1);
                ++refused;
                continue;
            }
            ++applied;
            r.playback();
            (void)e::world_hash(r);
        }
    std::printf("    %zu flips: %zu refused, %zu applied and played back (%llu Error diagnostics from dropped commands)\n", refused + applied, refused, applied,
                static_cast<unsigned long long>(jage::core::diagnostic_counts().error - errors_before));
    JAGE_CHECK(refused > 0 && applied > 0);
}
