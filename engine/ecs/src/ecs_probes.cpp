// Test-scene probes and CLI command of the ECS.
#include <algorithm>
#include <bit>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"

// The filter bench's components: internal fixtures, left out of docs, the C# surface and the inspector.
struct BenchFilterPos { float x = 0, y = 0, z = 0; };
struct BenchFilterVel { float x = 0, y = 0, z = 0; };
struct BenchFilterGate { std::uint32_t mode = 0; };
JAGE_COMPONENT(BenchFilterPos, 1) { b.internal(); JAGE_FIELD(x).doc("filter bench: position"); JAGE_FIELD(y).doc("filter bench: position"); JAGE_FIELD(z).doc("filter bench: position"); }
JAGE_COMPONENT(BenchFilterVel, 1) { b.internal(); JAGE_FIELD(x).doc("filter bench: velocity"); JAGE_FIELD(y).doc("filter bench: velocity"); JAGE_FIELD(z).doc("filter bench: velocity"); }
JAGE_COMPONENT(BenchFilterGate, 1) { b.internal(); b.enableable(); JAGE_FIELD(mode).doc("filter bench: the enableable component"); }

namespace jage::ecs {
namespace {

bool probe_world_round_trip() {
    World w;
    const Entity root = w.create<Parent>();  // component set from the registry
    const Entity child = w.create();
    if (!set_parent(w, child, root)) return false;
    const std::vector<std::uint8_t> bytes = bake(w);
    World back;
    std::vector<Entity> created;
    if (!load_baked(back, bytes, &created) || created.size() != 2) return false;
    const Entity c = created[0].valid() && parent_of(back, created[0]).valid() ? created[0] : created[1];
    return parent_of(back, c).valid() && depth_of(back, c) == 1;
}

// The row loop every system writes: a row counts while `enabled` says so (the loop of every engine system today).
float integrate_rows(Query& q, float dt) {
    float sum = 0;
    for (ChunkView& v : q.chunks()) {
        const std::span<BenchFilterPos> p = v.get<BenchFilterPos>();
        const std::span<const BenchFilterVel> vel = v.get_read<BenchFilterVel>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            p[r].x += vel[r].x * dt;
            p[r].y += vel[r].y * dt;
            p[r].z += vel[r].z * dt;
        }
        sum += p[0].x;
    }
    return sum;
}

// The same work over the set bits of each 64-row word.
float integrate_words(Query& q, float dt) {
    float sum = 0;
    for (ChunkView& v : q.chunks()) {
        const std::span<BenchFilterPos> p = v.get<BenchFilterPos>();
        const std::span<const BenchFilterVel> vel = v.get_read<BenchFilterVel>();
        for (std::uint32_t w = 0; w * 64 < v.count; ++w)
            for (std::uint64_t bits = v.row_word(w); bits != 0; bits &= bits - 1) {
                const std::uint32_t r = w * 64 + static_cast<std::uint32_t>(std::countr_zero(bits));
                p[r].x += vel[r].x * dt;
                p[r].y += vel[r].y * dt;
                p[r].z += vel[r].z * dt;
            }
        sum += p[0].x;
    }
    return sum;
}

template <typename Fn> double median_ns(int rounds, Fn&& fn) {
    std::vector<double> t;
    for (int i = 0; i < rounds; ++i) {
        const std::int64_t t0 = platform::monotonic_ns();
        fn();
        t.push_back(static_cast<double>(platform::monotonic_ns() - t0));
    }
    std::sort(t.begin(), t.end());
    return t[t.size() / 2];
}

// The costs of enable bits, shared values and query operations (manual 06): one thread, medians of the rounds.
int bench_filters() {
    constexpr int kRounds = 15;
    constexpr std::size_t kN = 1000000;
    const TypeId pos = type_id<BenchFilterPos>(), vel = type_id<BenchFilterVel>(), gate = type_id<BenchFilterGate>();
    volatile float sink = 0;
    {
        World w;
        const TypeId types[] = {pos, vel};
        for (std::size_t i = 0; i < kN; ++i) (void)w.create(types);
        QueryDesc d;
        d.all = {pos, vel};
        Query q(w, d);
        const double rows = median_ns(kRounds, [&] { sink = sink + integrate_rows(q, 0.016f); });
        const double words = median_ns(kRounds, [&] { sink = sink + integrate_words(q, 0.016f); });
        std::printf("ecs-bench filters: iterate %zu, no enableable type (unused): %.3f ms (%.3f ns per entity), by words %.3f ms\n", kN, rows / 1e6, rows / static_cast<double>(kN), words / 1e6);
    }
    {
        World w;
        const TypeId types[] = {pos, vel, gate};
        std::vector<Entity> es;
        es.reserve(kN);
        for (std::size_t i = 0; i < kN; ++i) es.push_back(w.create(types));
        QueryDesc d;
        d.all = {pos, vel, gate};
        Query q(w, d);
        std::size_t off = 0;
        for (const std::size_t every : {std::size_t{0}, std::size_t{10}, std::size_t{2}}) {
            if (every != 0)
                for (std::size_t i = off; i < kN; i += every) w.set_component_enabled(es[i], gate, false);
            const double rows = median_ns(kRounds, [&] { sink = sink + integrate_rows(q, 0.016f); });
            const double words = median_ns(kRounds, [&] { sink = sink + integrate_words(q, 0.016f); });
            std::printf("ecs-bench filters: iterate %zu, %zu%% disabled: %.3f ms (%.3f ns per entity), by words %.3f ms (%.3f ns per entity)\n", kN, every == 0 ? 0 : 100 / every,
                        rows / 1e6, rows / static_cast<double>(kN), words / 1e6, words / static_cast<double>(kN));
            off = 1;
        }
        // toggling 100 000 bits: one at a time, recorded and played back, as one query operation
        std::vector<Entity> some;
        for (std::size_t i = 3; i < kN; i += 10) some.push_back(es[i]);
        bool on = false;
        const double direct = median_ns(kRounds, [&] { for (const Entity e : some) w.set_component_enabled(e, gate, on); on = !on; });
        const double played = median_ns(kRounds, [&] {
            for (const Entity e : some) w.commands().set_component_enabled(e, gate, on);
            w.playback();
            on = !on;
        });
        std::printf("ecs-bench filters: toggle %zu bits: %.3f ms direct (%.2f ns each), %.3f ms recorded and played back (%.2f ns each)\n", some.size(), direct / 1e6,
                    direct / static_cast<double>(some.size()), played / 1e6, played / static_cast<double>(some.size()));
    }
    {
        World w;
        const TypeId types[] = {pos, vel, gate};
        for (std::size_t i = 0; i < 100000; ++i) (void)w.create(types);
        QueryDesc d;
        d.present = {gate};
        Query q(w, d);
        bool on = false;
        const double whole = median_ns(kRounds, [&] { (void)q.set_component_enabled(gate, on); on = !on; });
        const double count = median_ns(kRounds, [&] { sink = sink + static_cast<float>(q.entity_count()); });
        std::printf("ecs-bench filters: query set_component_enabled over 100000 rows: %.3f ms, entity_count %.3f ms\n", whole / 1e6, count / 1e6);
    }
    {
        constexpr TypeId kKey = core::fnv1a64("BenchFilterKey");
        World w;
        const TypeId types[] = {pos, vel};
        std::vector<Entity> es;
        for (std::size_t i = 0; i < 100000; ++i) {
            es.push_back(w.create(types));
            w.set_shared(es.back(), SharedValue{kKey, i % 16});
        }
        std::uint64_t round = 0;
        const double direct = median_ns(kRounds, [&] {
            ++round;
            for (std::size_t i = 0; i < es.size(); ++i) w.set_shared(es[i], SharedValue{kKey, (i + round) % 16});
        });
        const double played = median_ns(kRounds, [&] {
            ++round;
            for (std::size_t i = 0; i < es.size(); ++i) w.commands().set_shared(es[i], SharedValue{kKey, (i + round) % 16});
            w.playback();
        });
        std::printf("ecs-bench filters: change 100000 shared values (16 values, 2 components): %.3f ms direct (%.1f ns each), %.3f ms recorded and played back (%.1f ns each)\n",
                    direct / 1e6, direct / 1e5, played / 1e6, played / 1e5);
    }
    {
        constexpr TypeId kCell = core::fnv1a64("BenchFilterCell");
        World w;
        const TypeId types[] = {pos, vel};
        const std::int64_t t0 = platform::monotonic_ns();
        for (std::size_t i = 0; i < 100000; ++i) w.set_shared(w.create(types), SharedValue{kCell, i % 1000});
        const double build = static_cast<double>(platform::monotonic_ns() - t0);
        QueryDesc d;
        d.all = {pos, vel};
        d.shared = {SharedValue{kCell, 0}};
        Query q(w, d);
        std::uint64_t value = 0;
        std::size_t seen = 0;
        const double filtered = median_ns(kRounds, [&] {
            for (int k = 0; k < 1000; ++k) {
                const SharedValue sv{kCell, value++ % 1000};
                q.set_shared_filter(std::span<const SharedValue>(&sv, 1));
                seen += q.entity_count();
            }
        });
        QueryDesc all;
        all.all = {pos, vel};
        Query every(w, all);
        const double partitioned = median_ns(kRounds, [&] { sink = sink + integrate_rows(every, 0.016f); });
        World flat;
        for (std::size_t i = 0; i < 100000; ++i) (void)flat.create(types);
        Query flat_q(flat, all);
        const double unpartitioned = median_ns(kRounds, [&] { sink = sink + integrate_rows(flat_q, 0.016f); });
        const WorldMemory m = memory_use(w), fm = memory_use(flat);
        std::printf("ecs-bench filters: 1000 shared values over 100000 entities: built in %.3f ms; a filter change and its count %.2f us (%zu rows each); iterate all %.3f ms in %zu chunks "
                    "against %.3f ms in %zu chunks unpartitioned; chunk memory %.1f MiB against %.1f MiB, %zu archetypes\n",
                    build / 1e6, filtered / 1000 / 1e3, seen / (static_cast<std::size_t>(kRounds) * 1000), partitioned / 1e6, w.chunk_count(), unpartitioned / 1e6, flat.chunk_count(),
                    static_cast<double>(m.slab_committed_bytes) / 1048576.0, static_cast<double>(fm.slab_committed_bytes) / 1048576.0, w.archetype_count());
    }
    return 0;
}

int cmd_ecs_bench(std::span<const std::string_view> args) {
    for (const std::string_view a : args)
        if (a == "--filters") return bench_filters();
    const bool started = jobs::started();
    if (!started) jobs::start();
    World w;
    const TypeId types[] = {type_id<Parent>()};
    for (int i = 0; i < 1000000; ++i) (void)w.create(types);
    QueryDesc d; d.all = {type_id<Parent>()};
    Query q(w, d);
    auto chunks = q.chunks();
    const auto t0 = platform::monotonic_ns();
    jobs::Counter c;
    jobs::parallel_for(jobs::ParallelForDesc{"touch", "ecs", chunks.size(), 1, [&](std::size_t b, std::size_t e) {
        for (std::size_t k = b; k < e; ++k) for (auto& p : chunks[k].get<Parent>()) p.depth += 1;
    }, &c});
    jobs::wait(c);
    const auto t1 = platform::monotonic_ns();
    std::printf("ecs-bench: 1000000 entities over %zu chunks touched in %.3f ms on %u workers\n", chunks.size(), static_cast<double>(t1 - t0) / 1e6, jobs::worker_count());
    if (!started) jobs::stop();
    return 0;
}

}  // namespace
}  // namespace jage::ecs

JAGE_TEST_SCENE_PROBE("world-bake-round-trip", "ecs", &jage::ecs::probe_world_round_trip);
JAGE_COMMAND("ecs-bench", "ecs", "touch one million entities over the job system and print the time; --filters: the costs of enable bits, shared values and query operations", "[--filters]", &jage::ecs::cmd_ecs_bench, None,
             {.flags = "filters"});
