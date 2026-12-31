// World snapshots: round trips, worker-count continuation, forks, damaged snapshots, migration.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/section_bytes.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace e = jage::ecs;
namespace s = jage::schema;

struct SnapBody { s::Vec3 p{}; s::Vec3 v{}; };
JAGE_COMPONENT(SnapBody, 1) { JAGE_FIELD(p); JAGE_FIELD(v); }
struct SnapPadded {
    std::uint8_t flag = 0;   // 7 bytes of padding follow
    double value = 0;
    s::EntityRef target{};
};
JAGE_COMPONENT(SnapPadded, 1) { JAGE_FIELD(flag); JAGE_FIELD(value); JAGE_FIELD(target); }
struct SnapCargo {
    s::Buffer<std::int32_t> items{};
    s::StringId label{};
    s::Buffer<s::StringId> tags{};
};
JAGE_COMPONENT(SnapCargo, 1) { JAGE_FIELD(items); JAGE_FIELD(label); JAGE_FIELD(tags); }
// Version 2 is the test's, with the same fields.
struct SnapPouch { s::Buffer<std::int32_t> items{}; };
JAGE_SCHEMA_TRAITS_NAMED(SnapPouch, "SnapPouch");
struct SnapFlag { std::uint32_t value = 0; };
JAGE_COMPONENT(SnapFlag, 1) { b.enableable(); JAGE_FIELD(value); }
struct SnapTag {};
JAGE_COMPONENT(SnapTag, 1) {}
struct SnapGroup { std::uint32_t g = 0; };
JAGE_COMPONENT(SnapGroup, 1) { JAGE_FIELD(g); }

// The migration fixture: version 1 registered statically, version 2 by the test, same name.
struct SnapMigrantV1 { std::int32_t x = 0; float y = 0; };
JAGE_SCHEMA_TRAITS_NAMED(SnapMigrantV1, "SnapMigrant");
struct SnapMigrantV2 { std::int32_t x = 0; double y = 0; std::uint32_t z = 7; std::int32_t pad[6] = {}; };
JAGE_SCHEMA_TRAITS_NAMED(SnapMigrantV2, "SnapMigrant");
namespace {
void describe_v1(s::Builder<SnapMigrantV1>& b) { b.enableable(); JAGE_FIELD(x); JAGE_FIELD(y); }
void describe_v2(s::Builder<SnapMigrantV2>& b) { JAGE_FIELD(x); JAGE_FIELD(y); JAGE_FIELD(z); JAGE_FIELD(pad); }
void migrate_v1(jage::core::json::Value& v) {
    const jage::core::json::Value* x = v.find("x");
    v.set("z", jage::core::json::Value(static_cast<std::int64_t>(x != nullptr ? x->as_int() * 2 : -1)));
}
const s::Registration g_v1{[] { s::register_declared<SnapMigrantV1>("SnapMigrant", 1, true, &describe_v1); }};
void describe_pouch(s::Builder<SnapPouch>& b) { JAGE_FIELD(items); }
const s::Registration g_pouch{[] { s::register_declared<SnapPouch>("SnapPouch", 1, true, &describe_pouch); }};

std::shared_ptr<const e::Snapshot> snap_of(const e::World& w) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(e::capture(w, bytes, error));
    std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    if (snap == nullptr) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(snap != nullptr);
    return snap;
}

bool same_parts(const e::World& a, const e::World& b) {
    const e::WorldHash ha = e::hash_world(a), hb = e::hash_world(b);
    bool same = ha.value == hb.value && ha.parts.size() == hb.parts.size();
    for (std::size_t i = 0; i < ha.parts.size() && i < hb.parts.size(); ++i)
        if (ha.parts[i].hash != hb.parts[i].hash || ha.parts[i].name != hb.parts[i].name) {
            std::printf("    part %.*s differs\n", static_cast<int>(ha.parts[i].name.size()), ha.parts[i].name.data());
            same = false;
        }
    return same;
}

// A world with every kind of state: dense, padded, buffer and string components, host records.
void build_rich(e::World& w) {
    std::vector<e::Entity> bodies;
    for (int i = 0; i < 1500; ++i) {
        const e::Entity x = w.create<SnapBody, SnapPadded>();
        w.get<SnapBody>(x)->p = {static_cast<float>(i), 1, 2};
        SnapPadded pad;
        std::memset(&pad, 0xAB, sizeof pad);  // garbage in the padding: the snapshot zeroes it, the hash ignores it
        pad.flag = static_cast<std::uint8_t>(i);
        pad.value = i * 0.5;
        pad.target = s::EntityRef{bodies.empty() ? 0 : bodies.back().id()};
        *w.get<SnapPadded>(x) = pad;
        bodies.push_back(x);
    }
    // an empty chunk between full ones: the middle chunk's rows move away, the chunk stays
    const auto* arch = w.archetypes()[0].get();
    const std::uint32_t cap = arch->capacity();
    for (std::uint32_t r = 0; r < cap && cap * 2 < bodies.size(); ++r) w.add(bodies[cap + r], e::type_id<SnapTag>());
    for (int i = 0; i < 40; i += 3) w.destroy(bodies[static_cast<std::size_t>(i) * 7]);  // free list order matters
    for (int i = 0; i < 6; ++i) (void)w.create<SnapBody>();                           // reuses ids, generation 2
    for (int i = 1; i < 30; i += 4) w.set_enabled(bodies[static_cast<std::size_t>(i) * 11 + 1], false);
    for (int i = 0; i < 12; ++i) {
        const e::Entity c = w.create<SnapCargo>();
        SnapCargo* cargo = w.get<SnapCargo>(c);
        for (int k = 0; k <= i; ++k) cargo->items.push_back(k * i);
        cargo->label = s::intern("cargo-" + std::to_string(i % 4));
        cargo->tags.push_back(s::intern("hold"));
        if (i % 3 == 0) w.set_shared(c, e::SharedValue{e::type_id<SnapGroup>(), static_cast<std::uint64_t>(i % 2)});
    }
    w.advance_tick();
    w.advance_tick();
    (void)w.get<SnapBody>(bodies[1499]);  // stamps one column
    // pending host records: a create with a placeholder, values with buffers and padding, structure
    e::CommandBuffer& cb = w.commands();
    const e::Entity ph = cb.create<SnapBody, SnapCargo>();
    SnapCargo owned;
    owned.items = {5, 6, 7};
    owned.label = s::intern("pending");
    cb.set(ph, owned);
    SnapPadded padded;
    std::memset(&padded, 0xCD, sizeof padded);
    padded.flag = 9;
    padded.value = 2.5;
    cb.set(bodies[1498], padded);
    cb.destroy(bodies[1497]);
    cb.set_enabled(bodies[1496], false);
    cb.set_shared(bodies[1495], e::SharedValue{e::type_id<SnapGroup>(), 3});
    cb.add(bodies[1494], e::type_id<SnapTag>());
    w.command_barrier();
    cb.remove(bodies[cap], e::type_id<SnapTag>());
}

void fix_checksum(std::vector<std::uint8_t>& b) {
    const std::uint64_t c = jage::core::xxh64(b.data() + e::kSnapshotHeaderBytes, b.size() - e::kSnapshotHeaderBytes, e::kSnapshotChecksumSeed);
    std::memcpy(b.data() + 24, &c, 8);
}

// offset and size of the first section (the world section of e::capture)
void world_range(const std::vector<std::uint8_t>& b, std::uint64_t& off, std::uint64_t& size) {
    std::memcpy(&off, b.data() + 40, 8);
    std::memcpy(&size, b.data() + 48, 8);
}

// One step on a snapshot fixture world: play back, write every column, create and destroy, hash.
void run_a_step(e::World& w) {
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    w.playback();
    w.advance_tick();
    e::QueryDesc d;
    d.all = {e::type_id<SnapBody>()};
    e::Query q(w, d);
    e::Entity victim{};
    q.each_chunk([&](e::ChunkView& v) {
        for (SnapBody& b : v.get<SnapBody>()) b.p.x += 1.0f;
        if (v.count != 0) victim = v.entities()[0];
    });
    e::CommandBuffer& cb = w.commands();
    const e::Entity made = cb.create<SnapBody, SnapCargo>();
    cb.set(made, SnapCargo{{1, 2, 3}, s::intern("step"), {}});
    if (victim.valid()) cb.destroy(victim);
    w.playback();
    (void)e::world_hash(w);
    (void)errors;  // damaged commands may be dropped with an Error by playback: that is the documented behaviour, not a crash
}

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

}  // namespace

JAGE_TEST(snapshot, exact_state_round_trip_with_pending_commands) {
    e::World a;
    build_rich(a);
    JAGE_CHECK(a.pending_command_count() == 8);
    const std::shared_ptr<const e::Snapshot> snap = snap_of(a);
    e::World b;
    std::string error;
    JAGE_CHECK(e::restore(b, *snap, error));
    JAGE_CHECK(same_parts(a, b));
    JAGE_CHECK(b.tick() == a.tick() && b.entity_count() == a.entity_count() && b.archetype_count() == a.archetype_count() && b.chunk_count() == a.chunk_count());
    JAGE_CHECK(b.pending_command_count() == 8 && b.id() != a.id());
    // the bytes are a function of the state: the restored world captures to the same bytes
    const std::shared_ptr<const e::Snapshot> again = snap_of(b);
    JAGE_CHECK(again->bytes().size() == snap->bytes().size() && std::equal(again->bytes().begin(), again->bytes().end(), snap->bytes().begin()));
    // the pending records play back the same way, and what both record next resolves the same way
    a.playback();
    b.playback();
    JAGE_CHECK(same_parts(a, b));
    for (e::World* w : {&a, &b}) {
        e::CommandBuffer& cb = w->commands();
        const e::Entity ph = cb.create<SnapCargo>();
        cb.set(ph, SnapCargo{{1, 2}, s::intern("next"), {}});
        (void)w->create<SnapBody>();  // takes the next index of the free list in its order
        w->advance_tick();
        w->playback();
    }
    JAGE_CHECK(same_parts(a, b));
    // strings travel with the snapshot: the label texts are there
    e::QueryDesc cq;
    cq.all = {e::type_id<SnapCargo>()};
    e::Query q(b, cq);
    std::set<std::string> labels;
    q.each_chunk([&](e::ChunkView& v) { for (const SnapCargo& c : v.get_read<SnapCargo>()) labels.insert(std::string(s::intern_text(c.label))); });
    JAGE_CHECK(labels.contains("cargo-3") && labels.contains("pending") && labels.contains("next"));
    // an empty world and a world restored over a used one
    e::World empty;
    const std::shared_ptr<const e::Snapshot> none = snap_of(empty);
    JAGE_CHECK(e::restore(b, *none, error) && e::world_hash(b) == e::world_hash(empty) && b.entity_count() == 0 && b.archetype_count() == 0);
    JAGE_CHECK(q.entity_count() == 0);  // the query dropped its matches of the replaced archetypes
    JAGE_CHECK(e::restore(b, *snap, error) && q.entity_count() == 12);
}

JAGE_TEST(snapshot, refusals_leave_the_world_unchanged) {
    e::World a;
    build_rich(a);
    const std::shared_ptr<const e::Snapshot> snap = snap_of(a);
    const std::vector<std::uint8_t> good(snap->bytes().begin(), snap->bytes().end());
    std::string error;
    std::vector<std::uint8_t> bad = good;
    bad[0] = 'X';
    JAGE_CHECK(e::Snapshot::open(bad, error) == nullptr && error.find("magic") != std::string::npos);
    bad = good;
    bad[8] = 2;
    JAGE_CHECK(e::Snapshot::open(bad, error) == nullptr && error.find("format version") != std::string::npos);
    bad = good;
    bad.push_back(0);
    JAGE_CHECK(e::Snapshot::open(bad, error) == nullptr && error.find("bytes where the header says") != std::string::npos);
    bad = good;
    bad[good.size() / 2] ^= 0x10;
    JAGE_CHECK(e::Snapshot::open(bad, error) == nullptr && error.find("checksum") != std::string::npos);
    for (std::size_t n = 0; n < good.size(); n += n < 256 ? 1 : 4093)
        JAGE_CHECK(e::Snapshot::open(std::vector<std::uint8_t>(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(n)), error) == nullptr);
    // a newer component version than the registry's
    std::uint64_t off = 0, size = 0;
    world_range(good, off, size);
    bad = good;
    std::uint32_t version = 0;
    std::memcpy(&version, bad.data() + off + 28, 4);  // the first type of the table: tick, epoch, alive, count, hash, version
    version += 1;
    std::memcpy(bad.data() + off + 28, &version, 4);
    fix_checksum(bad);
    e::World target;
    JAGE_CHECK(e::restore(target, *e::Snapshot::open(good, error), error));
    const std::uint64_t before = e::world_hash(target);
    JAGE_CHECK(!e::restore(target, *e::Snapshot::open(bad, error), error) && error.find("only 1 here") != std::string::npos && e::world_hash(target) == before);
    // no world section, a section of another version, a restore while a CommandScope is open
    const e::SnapshotSection other{e::snapshot_tag("TEST"), 1, {1, 2, 3}};
    JAGE_CHECK(!e::restore(target, *e::Snapshot::open(e::build_snapshot(std::span<const e::SnapshotSection>(&other, 1)), error), error) && error.find("no world section") != std::string::npos);
    {
        const e::CommandScope scope(target, 1, 0);
        JAGE_CHECK(!e::restore(target, *snap, error) && error.find("CommandScope") != std::string::npos);
        std::vector<std::uint8_t> out;
        JAGE_CHECK(!e::capture(target, out, error) && error.find("CommandScope") != std::string::npos);
    }
    JAGE_CHECK(e::world_hash(target) == before);
}

// Truncations and flips of the world section: each restores a valid world or is refused cleanly.
JAGE_TEST(snapshot, truncated_and_corrupted_sections_are_refused) {
    e::World small;
    for (int i = 0; i < 40; ++i) {
        const e::Entity x = small.create<SnapPadded, SnapBody>();
        small.get<SnapPadded>(x)->target = s::EntityRef{x.id()};
        if (i % 5 == 0) {
            const e::Entity c = small.create<SnapCargo>();
            small.get<SnapCargo>(c)->items = {i, i + 1};
            small.get<SnapCargo>(c)->label = s::intern("small");
        }
    }
    for (int i = 0; i < 40; i += 6) small.destroy(e::Entity{static_cast<std::uint32_t>(i), 1});
    e::CommandBuffer& cb = small.commands();
    const e::Entity ph = cb.create<SnapCargo>();
    cb.set(ph, SnapCargo{{3}, s::intern("p"), {}});
    cb.destroy(e::Entity{1, 1});
    const std::shared_ptr<const e::Snapshot> snap = snap_of(small);
    const std::vector<std::uint8_t> good(snap->bytes().begin(), snap->bytes().end());
    std::uint64_t off = 0, size = 0;
    world_range(good, off, size);
    const std::vector<std::uint8_t> section(good.begin() + static_cast<std::ptrdiff_t>(off), good.begin() + static_cast<std::ptrdiff_t>(off + size));
    e::World target;
    std::string error;
    JAGE_CHECK(e::restore(target, *snap, error));
    const std::uint64_t baseline = e::world_hash(target);
    // damaged commands that restore are dropped by playback with an Error diagnostic, counted here
    std::size_t diagnostics = 0;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic&, void* user) { ++*static_cast<std::size_t*>(user); }, &diagnostics);
    std::size_t refused = 0, restored = 0, silent = 0;
    // truncations: every length up to 4096 bytes, then every 61st
    for (std::size_t n = 0; n < section.size(); n += n < 4096 ? 1 : 61) {
        const e::SnapshotSection cut{e::kWorldSection, e::kWorldSectionVersion, std::vector<std::uint8_t>(section.begin(), section.begin() + static_cast<std::ptrdiff_t>(n))};
        const std::shared_ptr<const e::Snapshot> s2 = e::Snapshot::open(e::build_snapshot(std::span<const e::SnapshotSection>(&cut, 1)), error);
        JAGE_CHECK(s2 != nullptr);
        error.clear();
        if (e::restore(target, *s2, error)) { ++silent; continue; }
        ++refused;
        const bool kept = !error.empty() && e::world_hash(target) == baseline;
        if (!kept) std::printf("    truncation at %zu: \"%s\"\n", n, error.c_str());
        JAGE_CHECK(kept);
    }
    JAGE_CHECK(silent == 0);
    // flips: every byte of the first 256 with three masks, then every 5th byte with the top bit; survivors are stepped
    for (std::size_t i = 0; i < section.size(); i += i < 256 ? 1 : 5) {
        for (const std::uint8_t mask : {std::uint8_t{0x01}, std::uint8_t{0x80}, std::uint8_t{0xFF}}) {
            if (i >= 256 && mask != 0x80) continue;
            std::vector<std::uint8_t> bytes = good;
            bytes[static_cast<std::size_t>(off + i)] ^= mask;
            fix_checksum(bytes);
            const std::shared_ptr<const e::Snapshot> s2 = e::Snapshot::open(std::move(bytes), error);
            JAGE_CHECK(s2 != nullptr);
            error.clear();
            if (e::restore(target, *s2, error)) {
                ++restored;
                run_a_step(target);
                JAGE_CHECK(e::restore(target, *snap, error) && e::world_hash(target) == baseline);
                continue;
            }
            ++refused;
            const bool kept = !error.empty() && e::world_hash(target) == baseline;
            if (!kept) std::printf("    flip at %zu: \"%s\"\n", i, error.c_str());
            JAGE_CHECK(kept);
        }
    }
    std::printf("    %zu-byte world section: %zu damaged copies refused with a reason and the world unchanged, %zu restored as valid worlds and played back and stepped\n", section.size(), refused, restored);
    jage::test::install_sink();
    std::printf("    playback and steps of the restored damaged worlds emitted %zu diagnostics (dropped placeholders of another scope)\n", diagnostics);
    JAGE_CHECK(refused > 1000);
}

// Captured at step 400 and restored, ecs-churn continues to the uninterrupted run's hashes.
JAGE_TEST(snapshot, a_section_count_whose_bytes_wrap_a_32_bit_size_is_refused) {
    std::vector<std::uint8_t> bytes;
    e::SectionWriter out{bytes};
    out.count(126322568u);  // times 34 is 2^32 + 16
    for (int i = 0; i < 4; ++i) out.put(std::uint32_t{0});
    std::uint32_t n = 0;
    e::BasicSectionReader<std::uint32_t> narrow(bytes);
    e::SectionReader reader(bytes);
    JAGE_CHECK(!narrow.count(n, 34) && !narrow.done() && !reader.count(n, 34));
    bytes[0] = 4;
    bytes[1] = bytes[2] = bytes[3] = 0;
    std::vector<std::uint32_t> values;
    JAGE_CHECK(e::BasicSectionReader<std::uint32_t>(bytes).array(values) && values.size() == 4 && !e::BasicSectionReader<std::uint32_t>(bytes).count(n, 5));
}

JAGE_TEST(snapshot, churn_continues_bit_identically_across_worker_counts) {
    const e::Scenario* churn = e::find_scenario("ecs-churn");
    JAGE_CHECK(churn != nullptr);
    constexpr std::uint64_t kSeed = 7, kAt = 400, kSteps = 1000;
    constexpr std::size_t kEntities = 2000;
    std::vector<std::uint64_t> reference;
    std::vector<std::uint8_t> captured;
    for (const unsigned workers : {1u, 4u}) {
        const Pool pool(workers);
        e::World w;
        w.set_phase_execution(workers == 1 ? e::PhaseExecution::Inline : e::PhaseExecution::Parallel);
        const std::unique_ptr<e::ScenarioRun> run = churn->create(w, kSeed, kEntities);
        std::vector<std::uint64_t> hashes{e::world_hash(w)};
        std::vector<std::uint8_t> bytes;
        for (std::uint64_t k = 1; k <= kSteps; ++k) {
            e::step_world(w, *run, k);
            hashes.push_back(e::world_hash(w));
            std::string error;
            if (k == kAt) JAGE_CHECK(e::capture(w, bytes, error));
        }
        if (reference.empty()) { reference = hashes; captured = bytes; continue; }
        JAGE_CHECK(hashes == reference && bytes == captured);
    }
    std::string error;
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(captured, error);
    JAGE_CHECK(snap != nullptr);
    struct Mode { unsigned workers; e::PhaseExecution execution; };
    const Mode modes[] = {{1, e::PhaseExecution::Auto}, {2, e::PhaseExecution::Auto}, {4, e::PhaseExecution::Auto}, {0, e::PhaseExecution::Auto},
                          {1, e::PhaseExecution::Inline}, {0, e::PhaseExecution::Inline}, {2, e::PhaseExecution::Parallel}, {0, e::PhaseExecution::Parallel}};
    for (const Mode& m : modes) {
        const Pool pool(m.workers);
        e::World w;
        w.set_phase_execution(m.execution);
        const std::unique_ptr<e::ScenarioRun> run = churn->create(w, kSeed, kEntities);  // the systems; its start state is replaced
        JAGE_CHECK(e::restore(w, *snap, error));
        JAGE_CHECK(e::world_hash(w) == reference[kAt]);
        bool same = true;
        for (std::uint64_t k = kAt + 1; k <= kSteps; ++k) {
            e::step_world(w, *run, k);
            if (e::world_hash(w) != reference[static_cast<std::size_t>(k)] && same) {
                std::printf("    %u workers, %.*s: differs at step %llu\n", jage::jobs::worker_count(), static_cast<int>(e::phase_execution_name(m.execution).size()),
                            e::phase_execution_name(m.execution).data(), static_cast<unsigned long long>(k));
                same = false;
            }
        }
        JAGE_CHECK(same);
    }
    std::printf("    ecs-churn %zu entities: snapshot at %llu (%zu bytes) continues to %llu bit-identically with 1, 2, 4 and %u workers in auto, inline and parallel phases, final %s\n", kEntities,
                static_cast<unsigned long long>(kAt), captured.size(), static_cast<unsigned long long>(kSteps), std::max(1u, jage::platform::hardware_threads()),
                e::hash_text(reference.back()).c_str());
}

JAGE_TEST(snapshot, file_round_trip_has_no_paths_and_fixed_bytes) {
    e::World w;
    build_rich(w);
    const std::shared_ptr<const e::Snapshot> snap = snap_of(w);
    const jage::test::TempDir dir_tmp_1("snapshot", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(jage::platform::create_directories(dir));
    const std::string file = jage::platform::join(dir, "rich.sfsnap");
    std::string error;
    JAGE_CHECK(snap->write_file(file, error));
    const std::shared_ptr<const e::Snapshot> back = e::Snapshot::read_file(file, error);
    JAGE_CHECK(back != nullptr && back->bytes().size() == snap->bytes().size() && std::equal(back->bytes().begin(), back->bytes().end(), snap->bytes().begin()));
    e::World r;
    JAGE_CHECK(back != nullptr && e::restore(r, *back, error) && same_parts(w, r));
    // no absolute path, no temp directory, no process identity in the bytes
    const std::string_view text(reinterpret_cast<const char*>(snap->bytes().data()), snap->bytes().size());
    JAGE_CHECK(text.find(dir) == std::string_view::npos && text.find(jage::platform::parent_path(dir)) == std::string_view::npos);
    JAGE_CHECK(text.find("/Users/") == std::string_view::npos && text.find("/home/") == std::string_view::npos);
    // two worlds built the same way in one process capture to the same bytes (ids differ)
    e::World twin;
    build_rich(twin);
    const std::shared_ptr<const e::Snapshot> twin_snap = snap_of(twin);
    JAGE_CHECK(twin_snap->bytes().size() == snap->bytes().size() && std::equal(twin_snap->bytes().begin(), twin_snap->bytes().end(), snap->bytes().begin()));
    // `jage world hash <snapshot>` in a second process prints the captured world's hash
    jage::platform::ProcessResult out;
    const std::string_view args[] = {"world", "hash", file};
    JAGE_CHECK(jage::test::run_process(jage::platform::executable_path(), args, out));
    JAGE_CHECK(out.stdout_text.find("world-hash " + e::hash_text(e::world_hash(w))) == 0);
    (void)jage::platform::remove_directory(dir);
}

// Forks of one snapshot share chunk images until they write; the same systems continue identically.
JAGE_TEST(snapshot, forks_share_blocks_continue_and_diverge) {
    const e::Scenario* churn = e::find_scenario("ecs-churn");
    const Pool pool(2);
    std::vector<std::uint64_t> reference;
    std::vector<std::uint8_t> bytes;
    {
        e::World w;
        const std::unique_ptr<e::ScenarioRun> run = churn->create(w, 3, 3000);
        for (std::uint64_t k = 1; k <= 300; ++k) {
            e::step_world(w, *run, k);
            std::string error;
            if (k == 200) JAGE_CHECK(e::capture(w, bytes, error));
            if (k >= 200) reference.push_back(e::world_hash(w));
        }
    }
    std::string error;
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(bytes, error);
    const std::uint64_t checksum = jage::core::xxh64(snap->bytes().data(), snap->bytes().size());
    constexpr int kForks = 64;
    struct Fork { e::World w; std::unique_ptr<e::ScenarioRun> run; };
    std::vector<std::unique_ptr<Fork>> forks;
    const std::int64_t t0 = jage::platform::monotonic_ns();
    for (int i = 0; i < kForks; ++i) {
        auto f = std::make_unique<Fork>();
        f->run = churn->create(f->w, i < kForks / 2 ? 3 : 1000 + static_cast<std::uint64_t>(i), 3000);
        forks.push_back(std::move(f));
    }
    const std::int64_t t1 = jage::platform::monotonic_ns();
    for (const auto& f : forks) JAGE_CHECK(e::fork(f->w, snap, error) && e::world_hash(f->w) == reference[0]);
    const std::int64_t t2 = jage::platform::monotonic_ns();
    const e::WorldMemory m = e::memory_use(forks[0]->w);
    JAGE_CHECK(m.shared_chunks == m.chunks && m.owned_chunk_bytes == 0 && m.shared_chunk_bytes > 0 && m.slab_committed_bytes == 0);
    std::printf("    %d forks of %zu entities in %zu chunks: %.1f us per fork (scenario setup %.1f us), %zu table bytes per fork, %zu chunk bytes shared\n", kForks,
                forks[0]->w.entity_count(), m.chunks, static_cast<double>(t2 - t1) / 1000.0 / kForks, static_cast<double>(t1 - t0) / 1000.0 / kForks, m.table_bytes,
                m.shared_chunk_bytes);
    // one fork steps while the others keep the snapshot's state
    e::step_world(forks[0]->w, *forks[0]->run, 201);
    JAGE_CHECK(e::world_hash(forks[0]->w) == reference[1] && e::world_hash(forks[1]->w) == reference[0]);
    JAGE_CHECK(e::memory_use(forks[0]->w).owned_chunk_bytes > 0 && e::memory_use(forks[0]->w).slab_committed_bytes > 0);
    std::set<std::uint64_t> diverged;
    for (int i = 0; i < kForks; ++i) {
        Fork& f = *forks[static_cast<std::size_t>(i)];
        for (std::uint64_t k = i == 0 ? 202 : 201; k <= 300; ++k) e::step_world(f.w, *f.run, k);
        if (i < kForks / 2) JAGE_CHECK(e::world_hash(f.w) == reference.back());
        else diverged.insert(e::world_hash(f.w));
    }
    JAGE_CHECK(diverged.size() == kForks / 2 && !diverged.contains(reference.back()));
    JAGE_CHECK(jage::core::xxh64(snap->bytes().data(), snap->bytes().size()) == checksum);
    // the snapshot outlives its handle while forks map it; a reset copies nothing it does not write
    const std::weak_ptr<const e::Snapshot> weak = snap;
    e::World last;
    JAGE_CHECK(e::fork(last, snap, error));
    forks.clear();
    JAGE_CHECK(!weak.expired() && e::world_hash(last) == reference[0]);
}

// The migration ladder: a version 1 snapshot restores after the registry moved to version 2.
JAGE_TEST(snapshot, older_schema_versions_restore_through_the_migration_ladder) {
    const e::TypeId mt = e::type_id<SnapMigrantV1>();
    std::vector<std::uint8_t> v1_bytes;
    std::vector<e::Entity> ids;
    std::uint32_t tick = 0;
    {
        e::World w;
        for (int i = 0; i < 700; ++i) {
            const e::TypeId types[] = {mt, e::type_id<SnapBody>(), e::type_id<SnapFlag>()};
            const e::Entity x = w.create(types);
            w.set_component_enabled(x, e::type_id<SnapFlag>(), i % 2 == 0);
            w.set_component_enabled(x, mt, false);
            *static_cast<SnapMigrantV1*>(w.get(x, mt)) = SnapMigrantV1{i, static_cast<float>(i) * 0.25f};
            w.get<SnapBody>(x)->p.x = static_cast<float>(i);
            ids.push_back(x);
        }
        for (int i = 0; i < 5; ++i) {
            const e::TypeId types[] = {mt, e::type_id<SnapCargo>()};
            const e::Entity x = w.create(types);
            *static_cast<SnapMigrantV1*>(w.get(x, mt)) = SnapMigrantV1{1000 + i, 1.5f};
            w.get<SnapCargo>(x)->items = {i};
            ids.push_back(x);
        }
        w.destroy(ids[3]);
        w.set_enabled(ids[5], false);
        w.advance_tick();
        tick = w.tick();
        std::string error;
        JAGE_CHECK(e::capture(w, v1_bytes, error));
    }
    s::register_declared<SnapMigrantV2>("SnapMigrant", 2, true, &describe_v2);
    s::register_migration("SnapMigrant", 1, &migrate_v1);
    std::string error;
    std::shared_ptr<const e::Snapshot> v2;
    {
        e::World r;
        const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(v1_bytes, error);
        JAGE_CHECK(snap != nullptr && e::restore(r, *snap, error));
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(r.entity_count() == 704 && r.tick() == tick && !r.alive(ids[3]) && !r.enabled(ids[5]) && r.enabled(ids[6]));
        bool values = true;
        for (std::size_t i = 0; i < ids.size(); ++i) {
            if (i == 3) continue;
            const auto* m = static_cast<const SnapMigrantV2*>(r.get_read(ids[i], mt));
            const int x = i < 700 ? static_cast<int>(i) : 1000 + static_cast<int>(i - 700);
            const double y = i < 700 ? static_cast<double>(static_cast<float>(i) * 0.25f) : 1.5;
            values = values && m != nullptr && m->x == x && m->y == y && m->z == static_cast<std::uint32_t>(2 * x);
            if (i < 700) values = values && r.component_enabled(ids[i], e::type_id<SnapFlag>()) == (i % 2 == 0);
            if (i < 700) values = values && r.get_read<SnapBody>(ids[i])->p.x == static_cast<float>(i);
            else values = values && r.get_read<SnapCargo>(ids[i])->items.size() == 1 && r.get_read<SnapCargo>(ids[i])->items[0] == static_cast<int>(i - 700);
        }
        JAGE_CHECK(values);
        // the migrated archetype repacked at the new capacity, columns stamped with the tick
        const e::Archetype* a = r.archetypes()[0].get();
        JAGE_CHECK(a->capacity() < 700 && a->chunk_count() == (699 + a->capacity() - 1) / a->capacity());
        // the migrated world captures as version 2 and restores exactly
        v2 = snap_of(r);
        e::World r2;
        JAGE_CHECK(e::restore(r2, *v2, error) && same_parts(r, r2));
    }
    // back at version 1 (no world holds the type now): version 2 is newer than the registry
    s::register_declared<SnapMigrantV1>("SnapMigrant", 1, true, &describe_v1);
    e::World r3;
    JAGE_CHECK(!e::restore(r3, *v2, error) && error.find("version 2 in the snapshot and only 1 here") != std::string::npos);
}

namespace {
std::vector<std::uint8_t> capture_bytes(const e::World& w) {
    std::vector<std::uint8_t> out;
    std::string error;
    JAGE_CHECK(e::capture(w, out, error));
    return out;
}
// the end of the world section of a single-section snapshot
std::size_t section_end(const std::vector<std::uint8_t>& b) {
    std::uint64_t off = 0, size = 0;
    world_range(b, off, size);
    return static_cast<std::size_t>(off + size);
}
bool refused_with(std::vector<std::uint8_t> bytes, std::string_view why) {
    fix_checksum(bytes);
    std::string error;
    const std::shared_ptr<const e::Snapshot> s2 = e::Snapshot::open(std::move(bytes), error);
    e::World w;
    const std::uint64_t before = e::world_hash(w);
    const bool refused = s2 != nullptr && !e::restore(w, *s2, error) && error.find(why) != std::string::npos && e::world_hash(w) == before;
    if (!refused) std::printf("    expected a refusal with \"%.*s\", got \"%s\"\n", static_cast<int>(why.size()), why.data(), error.c_str());
    return refused;
}
// The first field of the snapshot's first type is a buffer of integers and becomes one of buffers.
void make_buffer_of_buffers(std::vector<std::uint8_t>& b, std::string_view type, std::string_view field) {
    std::uint64_t off = 0, size = 0;
    world_range(b, off, size);
    // the type's name behind the header fields, the count of its fields, the field's name, its kind and its element's
    const std::size_t name = static_cast<std::size_t>(off) + 44 + type.size() + 4 + 4, kind = name + field.size();
    JAGE_CHECK(std::memcmp(b.data() + name, field.data(), field.size()) == 0 && b[kind] == static_cast<std::uint8_t>(s::Kind::Buffer) && b[kind + 1] == static_cast<std::uint8_t>(s::Kind::I32));
    b[kind + 1] = static_cast<std::uint8_t>(s::Kind::Buffer);
}
void put_u32(std::vector<std::uint8_t>& b, std::size_t at, std::uint32_t v) { std::memcpy(b.data() + at, &v, 4); }
void put_u64(std::vector<std::uint8_t>& b, std::size_t at, std::uint64_t v) { std::memcpy(b.data() + at, &v, 8); }

// a system that records structural changes from its chunk calls and leaves them pending
void record_from_chunks(e::World& w, e::ChunkView& v, void*) {
    e::CommandBuffer& cb = w.commands();
    const auto ents = v.entities();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        if (r % 3 == 0) {
            const e::Entity made = cb.create<SnapBody, SnapCargo>();
            cb.set(made, SnapCargo{{static_cast<std::int32_t>(r)}, s::intern("worker"), {}});
            SnapPadded pad;
            std::memset(&pad, 0x5A, sizeof pad);
            pad.flag = 1;
            cb.set(made, pad);
        } else if (r % 7 == 0) {
            cb.destroy(ents[r]);
        } else if (r % 5 == 0) {
            cb.set_enabled(ents[r], false);
        }
    }
}
}  // namespace

// Scope counts, set value kinds and layout changes are pinned: forged ones are refused.
JAGE_TEST(snapshot, forged_commands_and_layouts_are_refused) {
    {
        e::World w;
        (void)w.commands().create<SnapBody>();
        const std::vector<std::uint8_t> good = capture_bytes(w);
        // from the end: owned count, types, data size, one 40-byte record, record count, scope 0
        const std::size_t count_at = section_end(good) - 4 - 8 - 8 - 40 - 4 - 4;
        std::uint32_t count = 0;
        std::memcpy(&count, good.data() + count_at, 4);
        JAGE_CHECK(count == 1);
        for (const std::uint32_t forged : {0x80000000u, 0x7FFFFFFFu, 0u, 2u}) {
            std::vector<std::uint8_t> bad = good;
            put_u32(bad, count_at, forged);
            JAGE_CHECK(refused_with(bad, "placeholder count"));
        }
    }
    {
        e::World w;
        const e::Entity body = w.create<SnapBody>();
        (void)w.create<SnapCargo>();  // the type table describes SnapCargo
        w.commands().set(body, SnapBody{{1, 2, 3}, {4, 5, 6}});
        const std::vector<std::uint8_t> good = capture_bytes(w);
        // from the end: u32 owned count, the 24 value bytes, u64 data size, the record
        const std::size_t record = section_end(good) - 4 - 24 - 8 - 40;
        JAGE_CHECK(good[record] == 4 && good[record + 1] == 0);  // Set, raw bytes
        std::vector<std::uint8_t> bad = good;
        bad[record + 1] = 1;  // claims an owned value for a trivial type
        JAGE_CHECK(refused_with(bad, "names an owned value"));
        bad = good;
        put_u64(bad, record + 24, e::type_id<SnapCargo>());  // raw bytes over a type with buffers
        JAGE_CHECK(refused_with(bad, "carries raw bytes of a type with buffers"));
        // first table type with a renamed field at the same version; offset after the header fields
        std::uint64_t off = 0, size = 0;
        world_range(good, off, size);
        std::uint32_t name_len = 0;
        std::memcpy(&name_len, good.data() + off + 40, 4);
        const std::size_t field_name = static_cast<std::size_t>(off + 44 + name_len + 4 + 4);
        bad = good;
        bad[field_name] = static_cast<std::uint8_t>(bad[field_name] == 'q' ? 'r' : 'q');
        JAGE_CHECK(refused_with(bad, "another layout than the registry at the same version"));
    }
    {
        e::World w;
        (void)w.create<SnapCargo>();
        std::vector<std::uint8_t> bad = capture_bytes(w);
        make_buffer_of_buffers(bad, "SnapCargo", "items");
        JAGE_CHECK(refused_with(bad, "type SnapCargo has a buffer of buffers in its field items"));
    }
}

// Bug: under a newer version of the type such a snapshot ended the process. The migration asked each element for its size as a declared buffer has it.
JAGE_TEST(snapshot, an_older_snapshot_with_a_buffer_of_buffers_is_refused) {
    std::vector<std::uint8_t> bytes;
    {
        e::World w;
        w.get<SnapPouch>(w.create<SnapPouch>())->items = {1, 2, 3};
        bytes = capture_bytes(w);
    }
    make_buffer_of_buffers(bytes, "SnapPouch", "items");
    s::register_declared<SnapPouch>("SnapPouch", 2, true, &describe_pouch);
    s::register_migration("SnapPouch", 1, [](jage::core::json::Value&) {});
    JAGE_CHECK(refused_with(bytes, "type SnapPouch has a buffer of buffers in its field items"));
    s::register_declared<SnapPouch>("SnapPouch", 1, true, &describe_pouch);
}

// A pending command without a value that names command data is refused, so no reader offsets the empty data.
JAGE_TEST(snapshot, a_pending_command_without_a_value_that_names_data_is_refused) {
    e::World w;
    w.commands().destroy(w.create<SnapBody>());
    const std::vector<std::uint8_t> good = capture_bytes(w);
    // from the end: u32 owned count, u64 data size 0, the record
    const std::size_t record = section_end(good) - 4 - 8 - 40;
    JAGE_CHECK(good[record] == 1);  // Destroy
    std::vector<std::uint8_t> bad = good;
    put_u32(bad, record + 4, 32256);
    JAGE_CHECK(refused_with(bad, "without a value names command data"));
}

// Worker-recorded pending commands capture to the same bytes for any workers and execution.
JAGE_TEST(snapshot, worker_records_capture_to_the_same_bytes) {
    std::vector<std::uint8_t> reference;
    std::uint64_t played = 0;
    struct Mode { unsigned workers; e::PhaseExecution execution; };
    for (const Mode m : {Mode{1, e::PhaseExecution::Inline}, Mode{2, e::PhaseExecution::Parallel}, Mode{4, e::PhaseExecution::Parallel}, Mode{0, e::PhaseExecution::Parallel}, Mode{0, e::PhaseExecution::Auto}}) {
        const Pool pool(m.workers);
        e::World w;
        w.set_phase_execution(m.execution);
        for (int i = 0; i < 3000; ++i) {
            const e::Entity x = w.create<SnapBody, SnapPadded>();
            w.get<SnapBody>(x)->p.x = static_cast<float>(i);
        }
        w.commands().destroy(e::Entity{5, 1});  // a host record before the phase
        e::QueryDesc d;
        d.all = {e::type_id<SnapBody>()};
        e::Query q(w, d);
        std::vector<e::SystemDesc> systems{e::SystemDesc{"recorder", "test", &q, {}, &record_from_chunks, nullptr, {}}};
        e::run_systems(w, systems);
        JAGE_CHECK(w.pending_command_count() > 1000);
        const std::vector<std::uint8_t> bytes = capture_bytes(w);
        std::string error;
        const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(bytes, error);
        e::World r;
        JAGE_CHECK(snap != nullptr && e::restore(r, *snap, error) && e::world_hash(r) == e::world_hash(w));
        w.playback();
        r.playback();
        JAGE_CHECK(e::world_hash(r) == e::world_hash(w));
        if (reference.empty()) { reference = bytes; played = e::world_hash(w); continue; }
        if (bytes != reference) std::printf("    %u workers, %.*s: other bytes\n", jage::jobs::worker_count(), static_cast<int>(e::phase_execution_name(m.execution).size()), e::phase_execution_name(m.execution).data());
        JAGE_CHECK(bytes == reference && e::world_hash(w) == played);
    }
}

// Forks of one snapshot on different threads end at the hash of the same steps run alone (TSan).
JAGE_TEST(snapshot, forks_run_concurrently_on_threads) {
    e::World src;
    for (int i = 0; i < 5000; ++i) {
        const e::Entity x = src.create<SnapBody, SnapPadded>();
        src.get<SnapBody>(x)->p.x = static_cast<float>(i);
        if (i % 10 == 0) src.get<SnapPadded>(x)->target = s::EntityRef{x.id()};
    }
    std::string error;
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(capture_bytes(src), error);
    auto run = [&](e::World& w) {
        for (int k = 0; k < 40; ++k) run_a_step(w);
        return e::world_hash(w);
    };
    std::uint64_t alone = 0;
    {
        e::World w;
        JAGE_CHECK(e::fork(w, snap, error));
        alone = run(w);
    }
    constexpr int kThreads = 8;
    std::vector<std::uint64_t> hashes(kThreads, 0);
    {
        std::vector<jage::test::Thread> threads;
        for (int t = 0; t < kThreads; ++t)
            threads.emplace_back([&, t] {
                e::World w;
                std::string why;
                if (e::fork(w, snap, why)) hashes[static_cast<std::size_t>(t)] = run(w);
            });
        for (jage::test::Thread& th : threads) th.join();
    }
    for (const std::uint64_t h : hashes) JAGE_CHECK(h == alone);
}

// A restored world has the emptied chunks of the one it was taken from: a baked load goes to the same place in both.
JAGE_TEST(snapshot, a_baked_load_after_a_restore_takes_the_same_chunk) {
    e::World source;
    for (int i = 0; i < 40; ++i) source.create<e::StableId>();
    const std::vector<std::uint8_t> bytes = e::bake(source);
    e::World a;
    std::vector<std::vector<e::Entity>> cells(3);
    for (auto& cell : cells) JAGE_CHECK(e::load_baked(a, bytes, &cell));
    for (const e::Entity x : cells[1]) a.destroy(x);
    const std::shared_ptr<const e::Snapshot> snap = snap_of(a);
    e::World b;
    std::string error;
    JAGE_CHECK(snap != nullptr && e::restore(b, *snap, error));
    JAGE_CHECK(e::load_baked(a, bytes) && e::load_baked(b, bytes));
    JAGE_CHECK(a.archetypes()[0]->chunk_count() == 3 && a.chunk_count() == b.chunk_count() && e::world_hash(a) == e::world_hash(b));
}
