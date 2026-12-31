// Path requests as rows (manual 47, "Path requests"): the tick budget, the order, the replacement and the truncation
#include <algorithm>
#include <cstdio>
#include <vector>

#include "scenes.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace nav = jage::navigation;
namespace d = jage::navigation::detail;
using nav::Vec3;

namespace {

bool load(jage::ecs::World& w, std::string_view scene) {
    nav::TileSet set;
    std::string error;
    const bool ok = d::bake_reference(scene, set, error) && nav::load_tile_set(w, set, error);
    if (!ok) std::printf("    %.*s: %s\n", static_cast<int>(scene.size()), scene.data(), error.c_str());
    return ok;
}

}  // namespace

// Acceptance: 200 requests at 64 a tick are served 64, 64, 64, 8 in (request tick, StableId, entity) order, each with its event.
JAGE_TEST(requests, rows_are_served_in_request_order_within_the_tick_budget) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    struct Want { std::uint64_t tick, stable, id; };
    std::vector<Want> want;
    std::vector<jage::ecs::Entity> entities;
    for (int i = 0; i < 200; ++i) {
        const jage::ecs::Entity e = w.create();
        // ticks run against creation and the StableId against the entity, so neither creation nor the entity id gives the order
        const std::uint64_t tick = static_cast<std::uint64_t>(199 - i) / 3, stable = 1000 - static_cast<std::uint64_t>(i % 3);
        JAGE_CHECK(w.set(e, jage::ecs::StableId{stable}));
        JAGE_CHECK(nav::request_path(w, e, Vec3{4, 0, 4 + 0.25f * static_cast<float>(i)}, Vec3{60, 0, 60}, nav::NavQuery{}, tick));
        want.push_back(Want{tick, stable, e.id()});
        entities.push_back(e);
    }
    std::sort(want.begin(), want.end(), [](const Want& a, const Want& b) { return a.tick != b.tick ? a.tick < b.tick : a.stable != b.stable ? a.stable < b.stable : a.id < b.id; });
    std::size_t served = 0;
    std::vector<std::size_t> per_tick;
    for (int step = 0; step < 5; ++step) {
        s.step_once();
        const std::vector<nav::NavPathReady> events = nav::path_events(w);
        std::size_t now = 0;
        for (const jage::ecs::Entity e : entities) now += w.get_read<nav::NavPath>(e)->status != nav::NavStatus::Pending ? 1u : 0u;
        per_tick.push_back(now - served);
        bool in_order = events.size() == now - served;
        for (std::size_t i = 0; in_order && i < events.size(); ++i) in_order = events[i].entity.id == want[served + i].id && events[i].status == nav::NavStatus::Complete;
        JAGE_CHECK(in_order);
        served = now;
        std::printf("    step %d: %zu served, %u queued\n", step + 1, per_tick.back(), nav::queued_requests(w));
    }
    JAGE_CHECK(per_tick[0] == 64 && per_tick[1] == 64 && per_tick[2] == 64 && per_tick[3] == 8 && per_tick[4] == 0);
    JAGE_CHECK(nav::stats(w).searches == 200);
}

// Acceptance: a second request on the same entity replaces the pending one, and a request on a served row makes it pending again.
JAGE_TEST(requests, a_second_request_replaces_the_first) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "floor"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = w.create();
    JAGE_CHECK(nav::request_path(w, e, Vec3{4, 0, 4}, Vec3{60, 0, 4}, nav::NavQuery{}, 1));
    JAGE_CHECK(nav::request_path(w, e, Vec3{4, 0, 4}, Vec3{4, 0, 60}, nav::NavQuery{}, 2));
    s.step_once();
    Vec3 corners[16];
    nav::PathResult r;
    JAGE_CHECK(nav::take_path(w, e, corners, r));
    JAGE_CHECK(nav::path_events(w).size() == 1);
    JAGE_CHECK(r.status == nav::NavStatus::Complete && r.corners >= 2);
    if (r.corners >= 2) JAGE_CHECK(corners[r.corners - 1].x < 5 && corners[r.corners - 1].z > 59);
    JAGE_CHECK(nav::request_path(w, e, Vec3{4, 0, 4}, Vec3{60, 0, 4}, nav::NavQuery{}, 3));
    JAGE_CHECK(!nav::take_path(w, e, corners, r) && r.status == nav::NavStatus::Pending);
    s.step_once();
    JAGE_CHECK(nav::take_path(w, e, corners, r) && r.corners >= 2);
    if (r.corners >= 2) JAGE_CHECK(corners[r.corners - 1].x > 59);
    JAGE_CHECK(!nav::request_path(w, jage::ecs::Entity{}, Vec3{}, Vec3{}, nav::NavQuery{}, 4));
    // the current tick is the step nav.requests serves next
    JAGE_CHECK(nav::request_path(w, e, Vec3{4, 0, 4}, Vec3{60, 0, 4}, nav::NavQuery{}, nav::kCurrentTick));
    std::printf("    a request of the current tick after step 2 carries tick %llu\n", static_cast<unsigned long long>(w.get_read<nav::NavPath>(e)->tick));
    JAGE_CHECK(w.get_read<nav::NavPath>(e)->tick == 3);
    // the world's NavSettings row sets the budget
    const jage::ecs::Entity settings = w.create();
    nav::NavSettings few;
    few.paths_per_tick = 3;
    JAGE_CHECK(w.set(settings, few));
    std::vector<jage::ecs::Entity> more;
    for (int i = 0; i < 5; ++i) {
        more.push_back(w.create());
        JAGE_CHECK(nav::request_path(w, more.back(), Vec3{4, 0, 4}, Vec3{60, 0, 60}, nav::NavQuery{}, 10));
    }
    s.step_once();
    JAGE_CHECK(nav::path_events(w).size() == 3 && nav::queued_requests(w) == 3);
}

// Acceptance: a span shorter than the row sets truncated; the row holds the bits find_path gives; a world without a mesh serves nothing.
JAGE_TEST(requests, a_short_span_sets_truncated) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "wall"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity e = w.create();
    JAGE_CHECK(nav::request_path(w, e, Vec3{8, 0, 8}, Vec3{88, 0, 8}, nav::NavQuery{}, 0));
    s.step_once();
    Vec3 direct[64], full[64], two[2];
    nav::StableId direct_polys[2048], polys[2048];
    const nav::PathResult want = nav::find_path(w, Vec3{8, 0, 8}, Vec3{88, 0, 8}, nav::NavQuery{}, direct, direct_polys);
    nav::PathResult got, cut;
    JAGE_CHECK(nav::take_path(w, e, full, got, polys));
    JAGE_CHECK(nav::take_path(w, e, two, cut));
    std::printf("    %u corners, %u polygons; a span of 2: %u corners, truncated %d\n", got.corners, got.polygons, cut.corners, cut.truncated);
    JAGE_CHECK(want.status == nav::NavStatus::Complete && got.status == want.status && got.partial == want.partial && !got.truncated);
    JAGE_CHECK(got.corners == want.corners && got.corners >= 3 && got.polygons == want.polygons);
    JAGE_CHECK(std::equal(full, full + got.corners, direct, [](Vec3 a, Vec3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }));
    JAGE_CHECK(std::equal(polys, polys + got.polygons, direct_polys));
    JAGE_CHECK(cut.truncated && cut.corners == 2 && cut.status == nav::NavStatus::Complete);
    JAGE_CHECK(two[1].x == full[1].x && two[1].z == full[1].z);

    jage::ecs::World bare;
    jage::sim::Simulation bs(bare, 30);
    const jage::ecs::Entity b = bare.create();
    JAGE_CHECK(nav::request_path(bare, b, Vec3{8, 0, 8}, Vec3{88, 0, 8}, nav::NavQuery{}, 0));
    bs.step_once();
    nav::PathResult none;
    JAGE_CHECK(!nav::take_path(bare, b, full, none) && none.status == nav::NavStatus::Pending);
}
