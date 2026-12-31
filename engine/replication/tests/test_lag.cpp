// Lag compensation with capsule rigs, the client's tick and fraction, the reach cull and the large-world game's zone of 75 players and 1300 NPCs.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <limits>
#include <new>
#include <span>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/net/simulator.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/interest.hpp"
#include "jage/replication/lag.hpp"
#include "jage/replication/sea.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/test.hpp"
#include "jage/test/alloc.hpp"

using namespace jage::replication;
namespace ecs = jage::ecs;
namespace sc = jage::scene;
namespace schema = jage::schema;
using jage::test::check;

namespace {
std::atomic<bool>& g_watch = jage::test_alloc::watch;
std::atomic<std::uint64_t>& g_allocations = jage::test_alloc::count;
}  // namespace

namespace {

bool counts_allocations() { return jage::test_alloc::counts(); }

// a biped of the large-world game's kind: legs, torso and head capsules over the feet, zone 1 legs, 2 torso, 3 head
std::vector<HitCapsule> biped() {
    return {HitCapsule{{-0.12f, 0.1f, 0}, {-0.12f, 0.85f, 0}, 0.1f, 1}, HitCapsule{{0.12f, 0.1f, 0}, {0.12f, 0.85f, 0}, 0.1f, 1},
            HitCapsule{{0, 0.95f, 0}, {0, 1.45f, 0}, 0.2f, 2}, HitCapsule{{0, 1.6f, 0}, {0, 1.7f, 0}, 0.13f, 3},
            HitCapsule{{-0.2f, 1.4f, 0}, {-0.65f, 1.4f, 0}, 0.06f, 1}, HitCapsule{{0.2f, 1.4f, 0}, {0.65f, 1.4f, 0}, 0.06f, 1}};
}

schema::Quat yaw(float degrees) {
    const float h = degrees * 3.14159265f / 360.0f;
    return schema::Quat{0, static_cast<float>(jage::core::detmath::sin(static_cast<double>(h))), 0, static_cast<float>(jage::core::detmath::cos(static_cast<double>(h)))};
}

struct Lcg {
    std::uint64_t s;
    float next() {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<float>((s >> 40) & 0xffffff) / 16777216.0f;
    }
};

std::uint64_t body_type() { return jage::core::fnv1a64("lag.body") & ~(std::uint64_t{1} << 63); }

}  // namespace

JAGE_TEST(lag, capsules_hit_by_zone_at_the_tick_and_fraction_the_client_drew) {
    LagCompensation lag(64);
    const std::vector<HitCapsule> rig = biped();
    const std::uint32_t id = lag.add_rig(rig);
    check(id == 1 && lag.rig(id).size() == rig.size(), "a rig is registered with its capsules");
    const ecs::Entity body = ecs::Entity::from_id(42);
    // the body walks 1 m east a tick and turns 90 degrees from tick 30 to 31
    for (std::uint32_t t = 1; t <= 70; ++t) {
        lag.begin(NetTick{t}, 2);
        lag.add(1, body, 7, schema::Vec3{static_cast<float>(t), 0, 0}, yaw(t <= 30 ? 0.0f : 90.0f), 1, id, NetHitShape{}, false);
        lag.end();
    }
    RewindHit hit;
    const schema::Vec3 south{0, 0, 1};
    // at tick 20 the body stands at x 20: a ray from the south at head height hits the head, at knee height a leg, between the legs nothing
    check(lag.raycast(NetTick{20}, 1, schema::Vec3{20, 1.65f, -10}, south, 50, hit) && hit.entity == body && hit.zone == 3, "a ray at head height hits the head");
    check(std::fabs(hit.distance - (10 - 0.13f)) < 1e-3f, "the head is hit on its surface");
    check(lag.raycast(NetTick{20}, 1, schema::Vec3{20.12f, 0.5f, -10}, south, 50, hit) && hit.zone == 1, "a ray at the knee hits a leg");
    check(!lag.raycast(NetTick{20}, 1, schema::Vec3{20, 0.5f, -10}, south, 50, hit), "a ray between the legs misses");
    // the fraction: halfway from tick 19 to 20 the body stands at x 19.5
    check(lag.raycast(NetTick{20}, 0.5f, schema::Vec3{19.5f, 1.2f, -10}, south, 50, hit) && hit.zone == 2, "halfway between two ticks the torso stands halfway");
    check(!lag.raycast(NetTick{20}, 0.5f, schema::Vec3{20.0f, 1.65f, -10}, south, 50, hit), "the head is not where the whole tick has it");
    // the turn: at tick 25 the arms reach along x, at tick 40 along z
    check(lag.raycast(NetTick{25}, 1, schema::Vec3{25.55f, 1.4f, -10}, south, 50, hit) && hit.zone == 1, "an arm along x before the turn");
    check(!lag.raycast(NetTick{40}, 1, schema::Vec3{40.55f, 1.4f, -10}, south, 50, hit), "after the turn no arm reaches along x");
    check(lag.raycast(NetTick{40}, 1, schema::Vec3{30, 1.4f, 0.5f}, schema::Vec3{1, 0, 0}, 50, hit) && hit.zone == 1, "after the turn an arm reaches along z");
    // the history holds 64 ticks and the tick before a view: a rewind clamps at 62 ticks back
    check(lag.oldest().value == 7 && lag.newest().value == 70, "64 ticks are held");
    check(lag.clamp(NetTick{1}).value == 8, "a rewind further back clamps 62 ticks back, the tick before it held");
    // a capsule overlap (a melee spoke) touches the torso
    std::vector<RewindHit> touched;
    lag.overlap(NetTick{40}, 1, schema::Vec3{38, 1.2f, 0}, schema::Vec3{40.5f, 1.2f, 0}, 0.35f, touched);
    check(touched.size() == 1 && touched[0].entity == body, "a spoke touches the body");
    // a scaled body: twice the size, the head at 3.3 m
    LagCompensation big(64);
    const std::uint32_t big_rig = big.add_rig(rig);
    big.begin(NetTick{1}, 1);
    big.add(0, body, 7, schema::Vec3{}, schema::Quat{}, 2, big_rig, NetHitShape{}, false);
    big.end();
    check(big.raycast(NetTick{1}, 1, schema::Vec3{0, 3.3f, -10}, south, 50, hit) && hit.zone == 3, "a rig scales with its Transform");
}

// The rules of the sphere history hold for rigs: capsules solved in double at kilometres, no hit for a non-finite ray, a NaN range,
// a capsule of negative radius or a NaN scale, and no overlap for a NaN or negative query radius.
JAGE_TEST(lag, a_far_rig_keeps_its_precision_and_takes_nothing_non_finite) {
    LagCompensation lag(8);
    const HitCapsule pole{{0, 0, 0}, {0, 2, 0}, 0.5f, 4};
    const std::uint32_t id = lag.add_rig(std::span<const HitCapsule>(&pole, 1));
    const HitCapsule thin{{0, 0, 0}, {0, 2, 0}, -1, 5};
    const std::uint32_t negative = lag.add_rig(std::span<const HitCapsule>(&thin, 1));
    const schema::Vec3 c{1234.567f, 0, -2345.678f};
    const ecs::Entity body = ecs::Entity::from_id(7), ghostly = ecs::Entity::from_id(8), unsized = ecs::Entity::from_id(9);
    for (std::uint32_t t = 1; t <= 2; ++t) {
        lag.begin(NetTick{t}, 3);
        lag.add(0, body, 1, c, schema::Quat{}, 1, id, NetHitShape{}, false);
        lag.add(1, ghostly, 2, schema::Vec3{c.x, 0, c.z + 50}, schema::Quat{}, 1, negative, NetHitShape{}, false);
        lag.add(2, unsized, 3, schema::Vec3{c.x, 0, c.z + 100}, schema::Quat{}, std::numeric_limits<float>::quiet_NaN(), id, NetHitShape{}, false);
        lag.end();
    }
    int hits = 0, exact = 0;
    for (int k = 0; k < 64; ++k) {
        // unit directions from -90 to 88 degrees without libm: ((1 - u^2), 2u) / (1 + u^2)
        const double u = static_cast<double>(k) / 32.0 - 1.0;
        const double dx = (1 - u * u) / (1 + u * u), dz = 2 * u / (1 + u * u);
        const schema::Vec3 from{static_cast<float>(static_cast<double>(c.x) - dx * 3000.0 - dz * 0.35), 1, static_cast<float>(static_cast<double>(c.z) - dz * 3000.0 + dx * 0.35)};
        RewindHit hit;
        if (!lag.raycast(NetTick{2}, 1, from, schema::Vec3{static_cast<float>(dx), 0, static_cast<float>(dz)}, 3100, hit) || hit.entity != body) continue;
        ++hits;
        if (std::fabs(static_cast<double>(hit.distance) - (3000.0 - std::sqrt(0.25 - 0.35 * 0.35))) < 0.01) ++exact;
    }
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    RewindHit none;
    const bool nan_origin = lag.raycast(NetTick{2}, 1, schema::Vec3{nan, 1, c.z}, schema::Vec3{0, 0, 1}, 100, none);
    const bool inf_direction = lag.raycast(NetTick{2}, 1, schema::Vec3{c.x, 1, c.z - 10}, schema::Vec3{inf, 0, 1}, 100, none);
    const bool nan_range = lag.raycast(NetTick{2}, 1, schema::Vec3{c.x, 1, c.z - 10}, schema::Vec3{0, 0, 1}, nan, none);
    RewindHit beyond;
    const bool through = lag.raycast(NetTick{2}, 1, schema::Vec3{c.x, 1, c.z + 20}, schema::Vec3{0, 0, 1}, inf, beyond);
    std::vector<RewindHit> touched, nan_reach, negative_reach;
    lag.overlap(NetTick{2}, schema::Vec3{c.x, 1, c.z + 75}, 30, touched);
    lag.overlap(NetTick{2}, schema::Vec3{c.x, 1, c.z}, nan, nan_reach);
    lag.overlap(NetTick{2}, schema::Vec3{c.x, 1, c.z}, -0.25f, negative_reach);
    std::printf("rig at %.0f m: %d of 64 grazing rays from 3 km hit, %d within 1 cm; NaN origin %d, infinite direction %d, NaN range %d; past the pole %s; overlap of 30 m %zu\n",
                static_cast<double>(std::fabs(c.z)), hits, exact, nan_origin ? 1 : 0, inf_direction ? 1 : 0, nan_range ? 1 : 0, through ? "hits" : "misses", touched.size());
    check(hits == 64 && exact == 64, "every ray from 3 km hits the capsule it passes 0.35 m from, within a centimetre of the true distance");
    check(!nan_origin && !inf_direction && !nan_range, "a NaN origin, an infinite direction and a NaN range hit nothing");
    check(!through, "a capsule of negative radius and a rig of NaN scale are no shape to a ray of infinite range");
    check(touched.empty(), "nor to an overlap");
    check(nan_reach.empty() && negative_reach.empty(), "an overlap of NaN or negative radius reaches nothing");
}

// A ghost that moved while it was not recorded is still found by the cull, a shot without a range still hits, and a sphere overlap
// names the gap to each body's surface.
JAGE_TEST(lag, the_cull_finds_ghosts_that_moved_unrecorded_and_shots_without_a_range) {
    LagCompensation lag(16);
    Interest index(64);
    const ecs::Entity still = ecs::Entity::from_id((1ull << 32) | 1), mover = ecs::Entity::from_id((1ull << 32) | 2), hider = ecs::Entity::from_id((1ull << 32) | 3);
    const NetHitShape ball{0.5f, {}};
    // the mover is disabled for ticks 6 and 7 and comes back 400 m away; the hider is disabled from tick 6 while the index has it 610 m away
    for (std::uint32_t t = 1; t <= 10; ++t) {
        const schema::Vec3 mover_at{t < 6 ? 10.0f : 410.0f, 0, 0}, hider_at{t < 6 ? 20.0f : -600.0f, 0, 0};
        lag.begin(NetTick{t}, 3);
        lag.add(0, still, 1, schema::Vec3{}, schema::Quat{}, 1, 0, ball, true);
        if (t < 6 || t > 7) lag.add(1, mover, 2, mover_at, schema::Quat{}, 1, 0, ball, true);
        if (t < 6) lag.add(2, hider, 3, hider_at, schema::Quat{}, 1, 0, ball, true);
        lag.end();
        const std::vector<InterestGhost> placed{InterestGhost{0, schema::Vec3{}, true}, InterestGhost{1, mover_at, true}, InterestGhost{2, hider_at, true}};
        index.rebuild(placed);
        lag.use_index(&index, NetTick{t});
    }
    std::vector<ecs::Entity> seen;
    for (const HitCandidate& c : lag.gather(NetTick{5}, 1, schema::Vec3{15, 0, 0}, 8)) seen.push_back(c.entity);
    const auto has = [&](ecs::Entity e) { return std::find(seen.begin(), seen.end(), e) != seen.end(); };
    check(has(mover) && has(hider) && !has(still), "the cull finds a ghost that moved while disabled and one the index has elsewhere since");
    RewindHit hit;
    const float endless = std::numeric_limits<float>::infinity();
    check(lag.raycast(NetTick{10}, 1, schema::Vec3{-1000, 0, 0}, schema::Vec3{1, 0, 0}, endless, hit) && hit.entity == still && std::fabs(hit.distance - 999.5f) < 1e-3f,
          "a shot without a range hits the nearest body");
    check(lag.gather(NetTick{10}, 1, schema::Vec3{}, std::numeric_limits<float>::max()).size() == 2, "a gather without a range returns every recorded ghost");
    // equally far from two bodies: both by the gap to their surface and the point on it, the lower entity id first
    std::vector<RewindHit> touched;
    lag.overlap(NetTick{5}, schema::Vec3{5, 0, 0}, 5, touched);
    check(touched.size() == 2 && touched[0].entity == still && touched[1].entity == mover && std::fabs(touched[0].distance - 4.5f) < 1e-4f &&
              std::fabs(touched[1].distance - 4.5f) < 1e-4f && std::fabs(touched[0].point.x - 0.5f) < 1e-4f && std::fabs(touched[1].point.x - 9.5f) < 1e-4f,
          "a sphere overlap names the gap to each surface and a point on it");
}

JAGE_TEST(lag, a_large_zone_records_and_rewinds_without_allocating) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 0;
    o.clock = [&] { return now; };
    o.server.lag_ticks = 64;
    o.server.enter_radius = 104;
    o.server.leave_radius = 120;
    std::uint32_t player_rig = 0, npc_rig = 0;
    o.setup = [&](Session& s) {
        if (ServerReplication* sr = s.server()) {
            const ecs::Entity prefab = s.world().create<sc::Transform, NetHitRig>();
            GhostConfig g;
            g.name = "lag.body";
            (void)sr->register_prefab(prefab, g);
            const std::vector<HitCapsule> b = biped();
            player_rig = sr->lag().add_rig(b);
            npc_rig = sr->lag().add_rig(std::span<const HitCapsule>(b).first(4));
        }
    };
    LocalHost host(o);
    ServerReplication& server = *host.server().server();
    ecs::World& w = host.server().world();
    constexpr std::uint32_t kPlayers = 75, kNpcs = 1300;
    constexpr float kArea = 1000;
    std::vector<ecs::Entity> bodies;
    Lcg rng{17};
    for (std::uint32_t i = 0; i < kPlayers + kNpcs; ++i) {
        const ecs::Entity e = server.spawn(body_type(), 0);
        w.get<sc::Transform>(e)->position = schema::Vec3{rng.next() * kArea, 0, rng.next() * kArea};
        w.get<NetHitRig>(e)->rig = i < kPlayers ? player_rig : npc_rig;
        bodies.push_back(e);
    }
    std::vector<float> heading(bodies.size());
    for (float& h : heading) h = rng.next() * 6.2831853f;
    auto step = [&] {
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            sc::Transform& t = *w.get<sc::Transform>(bodies[i]);
            const float speed = i < kPlayers ? 6.0f / 30 : 2.0f / 30;
            // a body turns back at the border, so no step is longer than its speed
            const float x = t.position.x + static_cast<float>(jage::core::detmath::cos(static_cast<double>(heading[i]))) * speed, z = t.position.z + static_cast<float>(jage::core::detmath::sin(static_cast<double>(heading[i]))) * speed;
            if (x < 0 || x > kArea) heading[i] = 3.1415927f - heading[i];
            if (z < 0 || z > kArea) heading[i] = -heading[i];
            t.position.x = std::clamp(x, 0.0f, kArea);
            t.position.z = std::clamp(z, 0.0f, kArea);
            t.rotation = yaw(heading[i] * 57.29578f);
        }
        now += 1'000'000'000 / 30;
        host.update(now);
    };
    for (int i = 0; i < 80; ++i) step();
    check(server.lag().newest().valid() && server.lag().newest().value - server.lag().oldest().value == 63, "64 ticks of history");
    // the server's history write of every tick: the ECS reads of every ghost and the write
    double write_ns = 0;
    for (int i = 0; i < 300; ++i) {
        step();
        write_ns += server.stats().lag_ns;
    }
    // the write alone, watched for allocations once the history holds its size
    LagCompensation solo(64);
    const std::uint32_t solo_rig = solo.add_rig(biped());
    auto record = [&](std::uint32_t t) {
        solo.begin(NetTick{t}, static_cast<std::uint32_t>(bodies.size()));
        for (std::uint32_t i = 0; i < bodies.size(); ++i) {
            const sc::Transform& tr = *w.get_read<sc::Transform>(bodies[i]);
            solo.add(i, bodies[i], static_cast<std::int32_t>(i + 1), tr.position, tr.rotation, 1, solo_rig, NetHitShape{}, (i & 7) != 0);
        }
        solo.end();
    };
    for (std::uint32_t t = 1; t <= 64; ++t) record(t);
    g_allocations = 0;
    g_watch = true;
    for (std::uint32_t t = 65; t <= 364; ++t) record(t);
    g_watch = false;
    const std::uint64_t tick_allocations = g_allocations.load();
    // one teleport puts a body 400 m away: the cull still finds it where it stood
    sc::Transform& jumper = *w.get<sc::Transform>(bodies[kPlayers]);
    const schema::Vec3 stood = jumper.position;
    step();
    jumper.position = schema::Vec3{stood.x > 500 ? stood.x - 400 : stood.x + 400, 0, stood.z};
    for (int i = 0; i < 2; ++i) step();
    const LagCompensation& lag = server.lag();
    // the cull against a full scan, and the rewound queries from players' positions: 100 m of weapon range plus 5 m
    std::vector<std::uint32_t> mismatches;
    std::vector<ecs::Entity> culled, full;
    std::uint64_t candidates = 0, considered = 0;
    Lcg pick{99};
    const auto ignore_order = [](std::vector<ecs::Entity>& v) { std::sort(v.begin(), v.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); }); };
    for (int q = 0; q < 200; ++q) {
        const schema::Vec3 at = q == 0 ? stood : w.get_read<sc::Transform>(bodies[static_cast<std::size_t>(pick.next() * kPlayers)])->position;
        culled.clear();
        full.clear();
        // the view two ticks back as a client 66 ms behind draws it; the teleport stays within the history for the first 60
        const NetTick view{lag.newest().value - 2};
        for (const HitCandidate& c : lag.gather(view, 0.4f, at, 105)) culled.push_back(c.entity);
        considered += lag.considered();
        LagCompensation& mutable_lag = server.lag();
        mutable_lag.use_index(nullptr, NetTick{});
        for (const HitCandidate& c : lag.gather(view, 0.4f, at, 105)) full.push_back(c.entity);
        candidates += full.size();
        ignore_order(culled);
        ignore_order(full);
        if (culled != full) mismatches.push_back(static_cast<std::uint32_t>(q));
        step();  // the next send rebuilds the index
    }
    check(mismatches.empty(), "the reach cull from the interest index finds what a scan of every recorded ghost finds, a teleported body included");
    const double tested = static_cast<double>(considered) / 200.0;
    std::printf("    the cull tested %.0f of %zu recorded ghosts a query\n", tested, bodies.size());
    check(tested < static_cast<double>(bodies.size()) / 4, "the cull tests a fraction of the ghosts");
    std::vector<schema::Vec3> from, dir;
    for (int q = 0; q < 2000; ++q) {
        from.push_back(w.get_read<sc::Transform>(bodies[static_cast<std::size_t>(pick.next() * kPlayers)])->position);
        from.back().y = 1.5f;
        const float a = pick.next() * 6.2831853f;
        dir.push_back(schema::Vec3{static_cast<float>(jage::core::detmath::cos(static_cast<double>(a))), -0.02f, static_cast<float>(jage::core::detmath::sin(static_cast<double>(a)))});
    }
    RewindHit hit;
    std::uint32_t hits = 0;
    const NetTick at = NetTick{lag.newest().value - 3};
    (void)lag.raycast(at, 0.4f, from[0], dir[0], 100, hit);
    g_allocations = 0;
    g_watch = true;
    const std::int64_t q0 = jage::platform::monotonic_ns();
    for (std::size_t q = 0; q < from.size(); ++q) hits += lag.raycast(at, 0.4f, from[q], dir[q], 100, hit) ? 1u : 0u;
    const double query_ns = static_cast<double>(jage::platform::monotonic_ns() - q0) / static_cast<double>(from.size());
    {
        LagCompensation::Scope scope(server.lag(), w, at, 0.4f, from[0], 105);
    }
    g_watch = false;
    const std::uint64_t query_allocations = g_allocations.load();
    const double per_body = write_ns / 300.0 / static_cast<double>(bodies.size());
    std::printf("    75 players and 1300 NPCs, 64 ticks: history %.2f MiB (%.0f bytes per ghost and tick), write %.1f ns per body and tick (%.3f ms a tick), "
                "rewound raycast over 100 m %.0f ns (%u of %zu hit), %.1f candidates within 105 m, allocations %llu per 300 ticks, %llu per 2000 queries\n",
                static_cast<double>(lag.bytes()) / 1048576.0, static_cast<double>(lag.bytes()) / 64.0 / static_cast<double>(bodies.size()), per_body,
                write_ns / 300.0 / 1e6, query_ns, hits, from.size(), static_cast<double>(candidates) / 200.0, static_cast<unsigned long long>(tick_allocations),
                static_cast<unsigned long long>(query_allocations));
    check(per_body > 0 && query_ns > 0, "the history write and the rewound query are measured");
    if (counts_allocations()) check(tick_allocations == 0 && query_allocations == 0, "neither a recorded tick nor a rewound query or scope allocates");
}

// The view a client's NetTime publishes is the view lag compensation rewinds to: a ghost moving a metre a tick stands, rewound to the
// client's interpolation tick and fraction, where that client's frame drew it.
JAGE_TEST(lag, the_view_net_time_publishes_rewinds_to_where_the_client_drew_the_ghost) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.lag_ticks = 64;
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    const ecs::Entity mover = sw.create<sc::Transform, NetGhost>();
    ServerReplication& server = *host.server().server();
    double worst = 0;
    std::uint32_t frames = 0;
    for (int f = 0; f < 600; ++f) {
        sw.get<sc::Transform>(mover)->position.x = static_cast<float>(server.tick().value);
        now += 1'000'000'000 / 60;
        host.update(now);
        if (f < 240) continue;
        const NetTime* t = nullptr;
        ecs::Query time(cw, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
        time.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) t = &v.get_read<NetTime>()[0]; });
        ecs::Entity drawn{};
        ecs::Query ghosts(cw, ecs::QueryDesc{{ecs::type_id<sc::Transform>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        ghosts.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) drawn = v.entities()[0]; });
        if (t == nullptr || !t->interpolation_tick.valid() || !cw.alive(drawn)) continue;
        for (const HitCandidate& c : server.lag().gather(t->interpolation_tick, t->interpolation_fraction, schema::Vec3{}, std::numeric_limits<float>::max()))
            if (c.entity == mover) {
                worst = std::max(worst, std::fabs(static_cast<double>(c.position.x - cw.get_read<sc::Transform>(drawn)->position.x)));
                ++frames;
            }
    }
    std::printf("    %u frames: the rewound ghost stands at most %.4f m from where the client drew it\n", frames, worst);
    check(frames > 100, "the client draws the ghost and the server rewinds it");
    check(worst < 0.01, "the client's published view rewinds to its drawn pose, not a tick before it");
}

// A rewind scope rewinds the physics bodies as well: a ray inside it finds a kinematic ghost where it stood at the view, a ray after it
// where it stands now.
JAGE_TEST(lag, a_physics_query_in_a_rewind_scope_sees_the_rewound_body) {
    jage::physics::link_physics_components();
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 0;
    o.clock = [&] { return now; };
    o.server.lag_ticks = 64;
    o.setup = [](Session& s) {
        if (ServerReplication* sr = s.server()) {
            const ecs::Entity prefab = s.world().create<sc::Transform, jage::physics::RigidBody, jage::physics::Collider>();
            s.world().get<jage::physics::RigidBody>(prefab)->motion = jage::physics::MotionType::Kinematic;
            s.world().get<jage::physics::Collider>(prefab)->shape = jage::physics::ShapeKind::Sphere;
            GhostConfig g;
            g.name = "lag.body";
            (void)sr->register_prefab(prefab, g);
        }
    };
    LocalHost host(o);
    ServerReplication& server = *host.server().server();
    ecs::World& w = host.server().world();
    const ecs::Entity e = server.spawn(body_type(), 0);
    w.get<sc::Transform>(e)->position = schema::Vec3{10, 0, 0};
    auto step = [&](int n) { for (int i = 0; i < n; ++i) { now += 1'000'000'000 / 30; host.update(now); } };
    step(10);
    const NetTick there = server.lag().newest();
    w.get<sc::Transform>(e)->position = schema::Vec3{20, 0, 0};
    step(10);
    jage::physics::Hit in{}, after{};
    bool hit_in = false;
    {
        const LagCompensation::Scope scope(server.lag(), w, there, 1, schema::Vec3{}, -1);
        hit_in = jage::physics::raycast(w, {0, 0, 0}, {1, 0, 0}, 100, in);
    }
    const bool hit_after = jage::physics::raycast(w, {0, 0, 0}, {1, 0, 0}, 100, after);
    std::printf("    in the scope the ray hits at x %.3f, after it at %.3f\n", static_cast<double>(in.point.x), static_cast<double>(after.point.x));
    check(hit_in && std::fabs(in.point.x - 9.5f) < 1e-3f, "inside the scope the body stands where the view had it");
    check(hit_after && std::fabs(after.point.x - 19.5f) < 1e-3f, "after the scope it stands where it is");
}

// A kinematic body a game moved this tick keeps its sweep through a rewind scope opened before the physics step: the step gives it the
// velocity of the move, as without the scope.
JAGE_TEST(lag, a_rewind_scope_leaves_a_moved_kinematic_body_its_sweep) {
    jage::physics::link_physics_components();
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 0;
    o.clock = [&] { return now; };
    o.server.lag_ticks = 64;
    o.setup = [](Session& s) {
        if (ServerReplication* sr = s.server()) {
            const ecs::Entity prefab = s.world().create<sc::Transform, jage::physics::RigidBody, jage::physics::Collider>();
            s.world().get<jage::physics::RigidBody>(prefab)->motion = jage::physics::MotionType::Kinematic;
            s.world().get<jage::physics::Collider>(prefab)->shape = jage::physics::ShapeKind::Sphere;
            GhostConfig g;
            g.name = "lag.body";
            (void)sr->register_prefab(prefab, g);
        }
    };
    LocalHost host(o);
    ServerReplication& server = *host.server().server();
    ecs::World& w = host.server().world();
    const ecs::Entity e = server.spawn(body_type(), 0);
    w.get<sc::Transform>(e)->position = schema::Vec3{10, 0, 0};
    for (int i = 0; i < 10; ++i) { now += 1'000'000'000 / 30; host.update(now); }
    const NetTick there = server.lag().newest();
    jage::physics::step(w, 1.0f / 30);
    auto sweep = [&](bool scoped) {
        w.get<sc::Transform>(e)->position.x += 1.0f;
        if (scoped) { const LagCompensation::Scope scope(server.lag(), w, there, 1, schema::Vec3{}, -1); }
        jage::physics::step(w, 1.0f / 30);
        return jage::physics::body_state(w, e).linear_velocity.x;
    };
    const float plain = sweep(false), scoped = sweep(true);
    std::printf("    velocity after a 1 m move: %.3f m/s without a scope, %.3f with one\n", static_cast<double>(plain), static_cast<double>(scoped));
    check(std::fabs(plain - 30.0f) < 0.01f, "the move without a scope is a sweep of 30 m/s");
    check(std::fabs(scoped - plain) < 1e-4f, "the scope leaves the sweep as it was");
    g_allocations = 0;
    g_watch = true;
    { const LagCompensation::Scope scope(server.lag(), w, there, 1, schema::Vec3{}, -1); }
    g_watch = false;
    std::printf("    %llu allocations in a scope over a physics body\n", static_cast<unsigned long long>(g_allocations.load()));
    check(!counts_allocations() || g_allocations.load() == 0, "a scope over a body holds, poses and restores it without allocating");
}

// The cull through the interest index takes the index's quantised placing into account: a still sphere at x 0.9996, indexed at 1.000,
// is hit by a ray that reaches its surface only at 0.4996, as a full scan hits it.
JAGE_TEST(lag, the_index_cull_finds_a_ghost_its_quantised_placing_moved) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 0;
    o.clock = [&] { return now; };
    o.server.lag_ticks = 64;
    o.server.enter_radius = 104;
    o.server.leave_radius = 120;
    o.setup = [](Session& s) {
        if (ServerReplication* sr = s.server()) {
            const ecs::Entity prefab = s.world().create<sc::Transform, NetHitShape>();
            s.world().get<NetHitShape>(prefab)->radius = 0.5f;
            GhostConfig g;
            g.name = "lag.body";
            (void)sr->register_prefab(prefab, g);
        }
    };
    LocalHost host(o);
    ServerReplication& server = *host.server().server();
    ecs::World& w = host.server().world();
    const ecs::Entity e = server.spawn(body_type(), 0);
    w.get<sc::Transform>(e)->position = schema::Vec3{0.9996f, 0, 0};
    for (int i = 0; i < 10; ++i) { now += 1'000'000'000 / 30; host.update(now); }
    RewindHit hit;
    const bool found = server.lag().raycast(server.lag().newest(), 1, schema::Vec3{}, schema::Vec3{1, 0, 0}, 0.4997f, hit);
    std::printf("    hit %d at %.4f\n", found ? 1 : 0, static_cast<double>(hit.distance));
    check(found && hit.entity == e && std::fabs(hit.distance - 0.4996f) < 1e-3f, "the ray hits the sphere the index holds a few tenths of a millimetre away");
}

// A rewind scope every tick over bodies resting on a floor (one with its centre of mass off its origin) leaves the next steps as in a
// world that never rewound: the scope puts back Jolt's pose, velocities and sleep test, not only the pose.
JAGE_TEST(lag, a_rewind_scope_leaves_the_steps_after_it_as_a_world_that_never_rewound) {
    jage::physics::link_physics_components();
    const auto run = [](bool scoped) {
        std::int64_t now = 0;
        LocalHostOptions o;
        o.clients = 0;
        o.clock = [&now] { return now; };
        o.server.lag_ticks = 64;
        o.setup = [](Session& s) {
            ServerReplication* sr = s.server();
            if (sr == nullptr) return;
            const ecs::Entity floor = s.world().create<sc::Transform, jage::physics::Collider>();
            s.world().get<sc::Transform>(floor)->position = schema::Vec3{0, -0.5f, 0};
            s.world().get<jage::physics::Collider>(floor)->size = schema::Vec3{40, 1, 40};
            const ecs::Entity prefab = s.world().create<sc::Transform, jage::physics::RigidBody, jage::physics::Collider>();
            s.world().get<jage::physics::Collider>(prefab)->size = schema::Vec3{0.6f, 0.6f, 0.6f};
            GhostConfig g;
            g.name = "lag.rest";
            (void)sr->register_prefab(prefab, g);
        };
        LocalHost host(o);
        ServerReplication& server = *host.server().server();
        ecs::World& w = host.server().world();
        for (int i = 0; i < 4; ++i) {
            const ecs::Entity e = server.spawn(jage::core::fnv1a64("lag.rest") & ~(std::uint64_t{1} << 63), 0);
            w.get<sc::Transform>(e)->position = schema::Vec3{static_cast<float>(i) * 1.5f, 0.6f, 0};
            if (i == 2) w.get<jage::physics::RigidBody>(e)->center_of_mass = schema::Vec3{0.13f, 0.07f, -0.05f};
        }
        for (int f = 0; f < 120; ++f) {
            now += 1'000'000'000 / 30;
            host.update(now);
            if (scoped && f >= 4) { const LagCompensation::Scope scope(server.lag(), w, NetTick{server.lag().newest().value - 3}, 1, schema::Vec3{}, -1); }
        }
        const jage::physics::Stats st = jage::physics::stats(w);
        std::printf("    %s: %u of %u bodies awake, state %016llx\n", scoped ? "a scope every tick" : "no scope", st.active, st.dynamic, static_cast<unsigned long long>(jage::physics::state_hash(w)));
        return jage::physics::state_hash(w);
    };
    const std::uint64_t plain = run(false), scoped = run(true);
    check(plain == scoped, "the scopes leave no trace in the steps after them");
}

// A server that stands 500 ms and resumes: both NetTime's view and the command interpolation delay
// name what the client drew (never past the newest snapshot) and stay monotonic through the stand.
JAGE_TEST(lag, a_shot_during_a_server_stand_rewinds_to_where_the_client_drew_the_target) {
    constexpr std::int64_t kServerFrame = 1'000'000'000 / 60;
    constexpr std::int64_t kClientFrame = 1'000'000'000 / 60;
    std::int64_t now = 0, next_server = 0, last_client = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.send_hz = 30;
    o.server.lag_ticks = 64;
    o.setup = [](Session& s) {
        SeaRules rules;
        rules.npcs = 1;
        rules.push_every = 0;
        install_sea(s, rules);
    };
    LocalHost host(o);
    jage::net::SimProfile link;
    link.latency_ms = 50;
    (void)host.set_profile(0, link, link);
    ServerReplication& server = *host.server().server();
    ClientReplication& client = *host.client(0).client();
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    bool server_stands = false;

    const auto find_net_time = [&]() -> const NetTime* {
        const NetTime* t = nullptr;
        ecs::Query q(cw, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) t = &v.get_read<NetTime>()[0]; });
        return t;
    };
    const auto find_ship = [&]() -> ecs::Entity {
        ecs::Entity e{};
        ecs::Query q(sw, ecs::QueryDesc{{ecs::type_id<SeaShip>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) e = v.entities()[0]; });
        return e;
    };
    const auto find_npc = [&]() -> ecs::Entity {
        ecs::Entity e{};
        ecs::Query q(sw, ecs::QueryDesc{{ecs::type_id<SeaNpc>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) e = v.entities()[0]; });
        return e;
    };
    const auto dist3 = [](const schema::Vec3& a, const schema::Vec3& b) {
        const double dx = static_cast<double>(a.x) - static_cast<double>(b.x);
        const double dy = static_cast<double>(a.y) - static_cast<double>(b.y);
        const double dz = static_cast<double>(a.z) - static_cast<double>(b.z);
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    };

    struct SentShot {
        std::uint32_t shot_tick = 0;
        schema::Vec3 drawn{};
        bool in_stand = false;
    };
    std::deque<SentShot> pending_cmds;
    std::uint64_t prev_client_cmds = 0, prev_server_cmds = 0;
    double worst_delay_err_stand = 0, worst_delay_err_all = 0;
    double worst_view_err_stand = 0, worst_view_err_all = 0;
    double max_past_newest = 0, max_interp_back = 0;
    double prev_view = -1.0;
    std::uint32_t checked_view_stand = 0, checked_delay_stand = 0;
    ecs::Entity npc_s{}, ship_s{};
    std::int32_t npc_id = 0;

    auto step_frame = [&](bool measure, bool in_stand) {
        const std::int64_t target_ns = last_client + kClientFrame;
        for (; next_server <= target_ns; next_server += kServerFrame) {
            if (!server_stands) {
                host.update_server(now = next_server);
                const std::uint64_t server_cmds = server.stats().commands;
                // NetInterpolationDelay holds the newest command packet received in this server tick
                SentShot newest_shot{};
                bool received_shot = false;
                while (prev_server_cmds < server_cmds && !pending_cmds.empty()) {
                    ++prev_server_cmds;
                    newest_shot = pending_cmds.front();
                    pending_cmds.pop_front();
                    received_shot = true;
                }
                if (received_shot && measure && sw.alive(ship_s) && sw.alive(npc_s)) {
                    const NetTick rewound = server.lag().view_tick(sw, ship_s, NetTick{newest_shot.shot_tick});
                    for (const HitCandidate& hc : server.lag().gather(rewound, 1.0f, schema::Vec3{}, std::numeric_limits<float>::max())) {
                        if (hc.entity != npc_s) continue;
                        const double d = dist3(hc.position, newest_shot.drawn);
                        worst_delay_err_all = std::max(worst_delay_err_all, d);
                        if (newest_shot.in_stand) {
                            worst_delay_err_stand = std::max(worst_delay_err_stand, d);
                            ++checked_delay_stand;
                        }
                    }
                }
            }
        }
        now = last_client = target_ns;
        const ecs::Entity conn = client.connection();
        if (cw.alive(conn))
            if (const NetCommandTarget* ct = cw.get_read<NetCommandTarget>(conn); ct != nullptr && ct->target.id != 0)
                if (SeaHelm* h = cw.get<SeaHelm>(ecs::Entity::from_id(ct->target.id))) {
                    h->turn = 0.3f;
                    h->throttle = 1;
                }
        host.client(0).update(now);
        const NetTime* t = find_net_time();
        const ecs::Entity npc_c = npc_id != 0 ? client.ghost_entity(npc_id) : ecs::Entity{};
        const std::uint64_t cc = client.stats().commands;
        if (cc > prev_client_cmds) {
            for (std::uint64_t k = prev_client_cmds; k < cc; ++k) {
                SentShot shot;
                shot.shot_tick = client.predicted_tick().value > 0 ? client.predicted_tick().value - 1 : 0;
                if (cw.alive(npc_c)) shot.drawn = cw.get_read<sc::Transform>(npc_c)->position;
                shot.in_stand = in_stand;
                pending_cmds.push_back(shot);
            }
            prev_client_cmds = cc;
        }
        if (!measure || t == nullptr || !t->interpolation_tick.valid() || !cw.alive(npc_c) || !sw.alive(npc_s)) return;
        const double view = static_cast<double>(t->interpolation_tick.value) - 1.0 + static_cast<double>(t->interpolation_fraction);
        if (prev_view >= 0.0 && view < prev_view) max_interp_back = std::max(max_interp_back, prev_view - view);
        prev_view = view;
        if (t->confirmed_tick.valid()) max_past_newest = std::max(max_past_newest, view - static_cast<double>(t->confirmed_tick.value));
        const schema::Vec3 drawn = cw.get_read<sc::Transform>(npc_c)->position;
        for (const HitCandidate& hc : server.lag().gather(t->interpolation_tick, t->interpolation_fraction, schema::Vec3{}, std::numeric_limits<float>::max())) {
            if (hc.entity != npc_s) continue;
            const double d = dist3(hc.position, drawn);
            worst_view_err_all = std::max(worst_view_err_all, d);
            if (in_stand) {
                worst_view_err_stand = std::max(worst_view_err_stand, d);
                ++checked_view_stand;
            }
        }
    };

    // join and settle 2 s
    for (int f = 0; f < 180; ++f) {
        step_frame(false, false);
        if (npc_id == 0) {
            npc_s = find_npc();
            if (sw.alive(npc_s)) npc_id = server.ghost_info(npc_s).id;
        }
        if (!sw.alive(ship_s)) ship_s = find_ship();
    }
    check(npc_id != 0 && sw.alive(ship_s), "the sea ship and NPC spawned");
    // stand the server 500 ms (30 frames at 60 fps), then resume for 3 s (180 frames)
    server_stands = true;
    for (int f = 0; f < 30; ++f) step_frame(true, true);
    server_stands = false;
    for (int f = 0; f < 180; ++f) step_frame(true, f < 45);

    std::printf("    stand: view_frames=%u worst_view=%.4f m (all %.4f m), delay_shots=%u worst_delay=%.4f m (all %.4f m), past_newest=%.3f, interp_back=%.3f\n",
                checked_view_stand, worst_view_err_stand, worst_view_err_all, checked_delay_stand, worst_delay_err_stand, worst_delay_err_all, max_past_newest, max_interp_back);
    check(checked_view_stand >= 60 && checked_delay_stand >= 10, "shots were checked through the stall and post-stall stand");
    check(max_interp_back == 0.0, "NetTime.interpolation_tick stays monotonic through the stand");
    check(max_past_newest <= 1e-6, "NetTime's view never names a tick past the newest snapshot");
    check(worst_view_err_stand < 0.01 && worst_view_err_all < 0.01, "NetTime's view rewinds to where the client drew the NPC during and after the stand");
    check(worst_delay_err_stand < 0.35 && worst_delay_err_all < 0.35, "the command interpolation delay rewinds to where the client drew the NPC during the stand");
}
