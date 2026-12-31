// Navigation (manual 47): one test per acceptance point and failure class
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "DetourAssert.h"
#include "RecastAssert.h"
#include "recast.hpp"
#include "recast_qsort.hpp"
#include "scenes.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/test/test.hpp"

namespace nav = jage::navigation;
namespace d = jage::navigation::detail;
using nav::Vec3;

namespace {

std::string sha_hex(const std::vector<std::uint8_t>& bytes) {
    const jage::core::Sha256 s = jage::core::sha256(std::span<const std::uint8_t>(bytes.data(), bytes.size()));
    std::string out;
    char b[3];
    for (const std::uint8_t v : s.bytes) { std::snprintf(b, sizeof b, "%02x", v); out += b; }
    return out;
}

nav::TileSet bake(std::string_view scene) {
    nav::TileSet set;
    std::string error;
    const bool ok = d::bake_reference(scene, set, error);
    if (!ok) std::printf("    bake of %.*s: %s\n", static_cast<int>(scene.size()), scene.data(), error.c_str());
    JAGE_CHECK(ok);
    return set;
}

std::unique_ptr<nav::Mesh> mesh_of(const nav::TileSet& set) {
    std::string error;
    std::unique_ptr<nav::Mesh> m = nav::Mesh::create(nav::settings_of(set), 0, 64, error);
    JAGE_CHECK(m != nullptr);
    for (const nav::BakedTile& t : set.profiles[0].tiles) JAGE_CHECK(m->add_tile_copy(t.mesh_data, error));
    return m;
}

std::uint64_t mix(std::uint64_t h, const void* p, std::size_t n) { return jage::core::xxh64(p, n, h); }
// field by field, so no padding byte enters the hash
std::uint64_t mix_vec(std::uint64_t h, Vec3 v) { const float f[] = {v.x, v.y, v.z}; return mix(h, f, sizeof f); }
std::uint64_t mix_hit(std::uint64_t h, const nav::NavHit& hit) { h = mix_vec(h, hit.point); return mix(h, &hit.polygon.value, sizeof hit.polygon.value); }

// The answers of a fixed query set over the bridge world: paths, nearest polygons, rays and random points, hashed bit for bit.
std::uint64_t answers(const nav::Mesh& m) {
    std::uint64_t h = 0;
    const Vec3 ends[][2] = {{{8, 0, 48}, {88, 0, 48}}, {{48, 0, 8}, {48, 0, 88}}, {{10, 0, 72}, {86, 0, 72}}, {{48, 4, 72}, {48, 0, 30}}, {{4, 0, 4}, {92, 0, 92}}};
    for (const auto& e : ends) {
        Vec3 corners[64];
        nav::StableId polys[256];
        const nav::PathResult r = m.find_path(e[0], e[1], nav::NavQuery{}, corners, polys);
        h = mix(h, &r.status, 1);
        h = mix(h, &r.corners, sizeof r.corners);
        for (std::uint32_t c = 0; c < r.corners; ++c) h = mix_vec(h, corners[c]);
        h = mix(h, polys, sizeof(nav::StableId) * std::min<std::uint32_t>(r.polygons, 256));
        nav::NavHit hit;
        if (m.sample(e[0], nav::NavQuery{}, hit)) h = mix_hit(h, hit);
        nav::RayResult ray;
        if (m.raycast(e[0], e[1], nav::NavQuery{}, ray)) {
            const std::uint8_t hit_bit = ray.hit ? 1 : 0;
            h = mix(h, &hit_bit, 1);
            h = mix(h, &ray.t, sizeof ray.t);
            h = mix_vec(mix_vec(h, ray.point), ray.normal);
            h = mix(h, &ray.polygon.value, sizeof ray.polygon.value);
        }
    }
    jage::core::Rng rng = jage::core::Rng::stream(7, "navigation.order");
    for (int i = 0; i < 32; ++i) {
        nav::NavHit p;
        if (m.random_point(nav::NavQuery{}, rng, p)) h = mix_hit(h, p);
    }
    return h;
}

// random points a walk reaches on the bridge scene: about the block's side, the deck's foot and the deck, and across tile borders
std::uint64_t reachable_answers(const nav::Mesh& m) {
    std::uint64_t h = 0;
    jage::core::Rng rng = jage::core::Rng::stream(7, "navigation.reachable");
    const Vec3 from[] = {{36, 0, 48}, {12, 0, 72}, {40, 4, 72}, {32, 0, 32}};
    for (const Vec3 f : from)
        for (const float radius : {6.0f, 30.0f})
            for (int i = 0; i < 8; ++i) {
                nav::NavHit p;
                if (m.random_reachable_point(f, radius, nav::NavQuery{}, rng, p)) h = mix_hit(h, p);
            }
    return h;
}

}  // namespace

// Acceptance: the stable sort behind Recast's qsort keeps equal keys in their order, where a C library's qsort may not.
JAGE_TEST(digest, the_qsort_mapping_is_a_stable_sort) {
    struct Item { int key, order; };
    std::vector<Item> items;
    for (int i = 0; i < 1000; ++i) items.push_back(Item{(i * 7919) % 13, i});
    qsort(items.data(), items.size(), sizeof(Item), [](const void* a, const void* b) { return static_cast<const Item*>(a)->key - static_cast<const Item*>(b)->key; });
    bool stable = true;
    for (std::size_t i = 1; i < items.size(); ++i) stable = stable && (items[i - 1].key < items[i].key || (items[i - 1].key == items[i].key && items[i - 1].order < items[i].order));
    JAGE_CHECK(stable);
}

// Acceptance: a baked tile set is the same bytes on every machine and for any worker count; its SHA-256 is pinned for every platform.
JAGE_TEST(digest, a_baked_tile_set_has_its_pinned_digest) {
    const nav::TileSet bridge = bake("bridge"), steps = bake("steps");
    const std::string b = sha_hex(nav::write_tile_set(bridge)), s = sha_hex(nav::write_tile_set(steps));
    std::printf("    bridge %zu tiles sha256 %s\n    steps %zu tiles sha256 %s\n", bridge.profiles[0].tiles.size(), b.c_str(), steps.profiles[0].tiles.size(), s.c_str());
    JAGE_CHECK(b == "c20c767e3b5254593ea65b598b74657fb919bc6488d5a378059bccdeb8fb4d51");
    JAGE_CHECK(s == "7638ce7e07b25e81681a110358464a8072b138e96765f9eca9e14cf1cd05105b");
    jage::jobs::ScopedStart pool(4);
    nav::BakeTriangles g;
    JAGE_CHECK(d::reference_scene("bridge", g));
    const nav::NavSettings settings;
    nav::TileSet parallel = bridge;
    std::string error;
    JAGE_CHECK(nav::bake_tiles(settings, 0, g, nav::tiles_touched(nav::profile_of(settings, 0), g), parallel.profiles[0].tiles, error, 0));
    JAGE_CHECK(sha_hex(nav::write_tile_set(parallel)) == b);
    nav::TileSet back;
    const std::vector<std::uint8_t> bytes = nav::write_tile_set(bridge);
    JAGE_CHECK(nav::read_tile_set(bytes, back, error) && nav::write_tile_set(back) == bytes);
}

constexpr std::uint64_t kPinnedState = 0x37481d04e49a1cb9ull;
constexpr std::uint64_t kPinnedAnswers = 0x1a008f4984f02201ull;
constexpr std::uint64_t kPinnedReachable = 0x97fea27b0c9bc5f8ull;

// Acceptance: 24 seeded orders of arrival, with removals and re-adds, give one state hash, one answer to every query and no full link pool.
JAGE_TEST(order, the_order_tiles_arrive_in_changes_no_answer) {
    const nav::TileSet set = bake("bridge");
    const std::vector<nav::BakedTile>& tiles = set.profiles[0].tiles;
    std::uint32_t stacked = 0;
    for (const nav::BakedTile& t : tiles) stacked += t.layer > 0 ? 1u : 0u;
    std::printf("    %zu tiles, %u of them stacked layers\n", tiles.size(), stacked);
    JAGE_CHECK(tiles.size() >= 9 && stacked > 0);
    std::uint64_t first_state = 0, first_answers = 0, first_reachable = 0;
    for (std::uint64_t seed = 0; seed < 24; ++seed) {
        std::string error;
        std::unique_ptr<nav::Mesh> m = nav::Mesh::create(nav::settings_of(set), 0, 64, error);
        JAGE_CHECK(m != nullptr);
        std::vector<std::size_t> order(tiles.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        jage::core::Rng rng = jage::core::Rng::stream(seed, "navigation.order.arrival");
        jage::core::shuffle(std::span<std::size_t>(order), rng);
        for (const std::size_t i : order) JAGE_CHECK(m->add_tile_copy(tiles[i].mesh_data, error));
        // a third leaves and comes back in another order
        std::vector<std::size_t> leave(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(order.size() / 3));
        for (const std::size_t i : leave) JAGE_CHECK(m->remove_tile(tiles[i].x, tiles[i].z, tiles[i].layer));
        jage::core::shuffle(std::span<std::size_t>(leave), rng);
        for (const std::size_t i : leave) JAGE_CHECK(m->add_tile_copy(tiles[i].mesh_data, error));
        const std::uint64_t state = m->state_hash(), ans = answers(*m), reach = reachable_answers(*m);
        JAGE_CHECK(m->stats().full_link_pools == 0);
        if (seed == 0) { first_state = state; first_answers = ans; first_reachable = reach; }
        JAGE_CHECK(state == first_state);
        JAGE_CHECK(ans == first_answers);
        JAGE_CHECK(reach == first_reachable);
    }
    std::printf("    state %016llx answers %016llx reachable %016llx\n", static_cast<unsigned long long>(first_state), static_cast<unsigned long long>(first_answers), static_cast<unsigned long long>(first_reachable));
    // the same bits on every machine: the state and the answers pinned, as the tile bytes are in navigation.digest
    JAGE_CHECK(first_state == kPinnedState);
    JAGE_CHECK(first_answers == kPinnedAnswers);
    JAGE_CHECK(first_reachable == kPinnedReachable);
}

// Acceptance: a random point within a radius lies on ground a walk inside that circle reaches: behind the wall only when its gap lies in the circle.
JAGE_TEST(order, a_random_point_within_a_radius_is_reachable_inside_it) {
    const std::unique_ptr<nav::Mesh> m = mesh_of(bake("wall"));
    jage::core::Rng rng = jage::core::Rng::stream(3, "navigation.around");
    const Vec3 from{44, 0, 8};
    const nav::NavQuery q;
    // 400 points within `radius`: the furthest from the centre, and how many lie behind the wall
    const auto draw = [&](float radius, float& furthest) {
        std::uint32_t behind = 0;
        furthest = 0;
        for (int i = 0; i < 400; ++i) {
            nav::NavHit p;
            JAGE_CHECK(m->random_reachable_point(from, radius, q, rng, p));
            furthest = std::max(furthest, std::sqrt((p.point.x - from.x) * (p.point.x - from.x) + (p.point.z - from.z) * (p.point.z - from.z)));
            behind += p.point.x > 48 ? 1u : 0u;
        }
        return behind;
    };
    float near = 0, wide = 0;
    const std::uint32_t near_behind = draw(10, near), wide_behind = draw(40, wide);
    std::printf("    radius 10: furthest %.3f m, %u of 400 behind the wall; 40: %.3f m, %u\n", static_cast<double>(near), near_behind, static_cast<double>(wide), wide_behind);
    JAGE_CHECK(near <= 10.001f && near > 9 && near_behind == 0);
    JAGE_CHECK(wide <= 40.001f && wide > 36 && wide_behind > 100);
    nav::NavHit none;
    JAGE_CHECK(!m->random_reachable_point(Vec3{500, 0, 500}, 10, q, rng, none) && !m->random_reachable_point(from, 0, q, rng, none));
}

// Acceptance: a search without a corner span answers whether a spot is reachable: Complete and not partial.
JAGE_TEST(order, a_path_without_corners_tells_whether_a_spot_is_reachable) {
    const std::unique_ptr<nav::Mesh> m = mesh_of(bake("wall"));
    const auto reachable = [&](Vec3 to) {
        const nav::PathResult r = m->find_path(Vec3{8, 0, 8}, to, nav::NavQuery{}, {});
        return r.status == nav::NavStatus::Complete && !r.partial;
    };
    // round the wall, the top of the wall, a point off the mesh
    const bool round = reachable(Vec3{88, 0, 8}), top = reachable(Vec3{48, 3, 12}), off = reachable(Vec3{300, 0, 8});
    std::printf("    round the wall %d, its top %d, off the mesh %d\n", round, top, off);
    JAGE_CHECK(round && !top && !off);
}

// Acceptance (editor view): the outline lists tiles and polygons in stable order for every arrival order; a tile border edge whose
// neighbour tile is missing is Open, and Joined once the neighbour is there.
JAGE_TEST(order, the_outline_is_in_stable_order_and_names_borders_without_a_neighbour) {
    const nav::TileSet set = bake("bridge");
    const std::vector<nav::BakedTile>& tiles = set.profiles[0].tiles;
    const auto count = [](const nav::MeshOutline& o, nav::NavEdge e) { return static_cast<std::size_t>(std::count(o.edges.begin(), o.edges.end(), e)); };
    nav::MeshOutline whole, reversed;
    mesh_of(set)->outline(whole);
    std::string error;
    std::unique_ptr<nav::Mesh> back = nav::Mesh::create(nav::settings_of(set), 0, 64, error);
    for (std::size_t i = tiles.size(); i-- > 0;) JAGE_CHECK(back->add_tile_copy(tiles[i].mesh_data, error));
    back->outline(reversed);
    bool ordered = whole.tiles.size() == tiles.size() && !whole.polygons.empty() && whole.corners.size() == whole.edges.size();
    for (std::size_t i = 1; i < whole.polygons.size(); ++i) ordered = ordered && whole.polygons[i - 1].id < whole.polygons[i].id;
    std::uint32_t polygons = 0;
    for (const nav::BakedTile& t : tiles) polygons += t.polygons;
    bool same = whole.polygons.size() == reversed.polygons.size() && whole.edges == reversed.edges && whole.corners.size() == reversed.corners.size();
    for (std::size_t i = 0; same && i < whole.polygons.size(); ++i) same = whole.polygons[i].id == reversed.polygons[i].id && whole.polygons[i].area == reversed.polygons[i].area;
    for (std::size_t i = 0; same && i < whole.corners.size(); ++i) same = whole.corners[i].x == reversed.corners[i].x && whole.corners[i].y == reversed.corners[i].y && whole.corners[i].z == reversed.corners[i].z;
    const std::size_t joined = count(whole, nav::NavEdge::Joined), open = count(whole, nav::NavEdge::Open);
    // the middle tile of the 3 x 3 grid leaves: its four neighbours' edges towards it open
    std::unique_ptr<nav::Mesh> holed = mesh_of(set);
    const nav::BakedTile* middle = nullptr;
    for (const nav::BakedTile& t : tiles) if (t.x == 1 && t.z == 1 && t.layer == 0) middle = &t;
    JAGE_CHECK(middle != nullptr);
    if (middle == nullptr) return;
    JAGE_CHECK(holed->remove_tile(1, 1, 0));
    nav::MeshOutline gap;
    holed->outline(gap);
    std::printf("    %zu tiles, %zu polygons (%u baked), %zu corners; joined %zu open %zu, without the middle tile joined %zu open %zu\n", whole.tiles.size(), whole.polygons.size(), polygons,
                whole.corners.size(), joined, open, count(gap, nav::NavEdge::Joined), count(gap, nav::NavEdge::Open));
    JAGE_CHECK(ordered && same && whole.polygons.size() == polygons);
    JAGE_CHECK(joined > 0 && count(gap, nav::NavEdge::Open) > open && count(gap, nav::NavEdge::Joined) < joined);
    JAGE_CHECK(holed->add_tile_copy(middle->mesh_data, error));
    nav::MeshOutline healed;
    holed->outline(healed);
    JAGE_CHECK(healed.edges == whole.edges);
}

// Acceptance: the large-world game's profile climbs a 0.9 m step and not a 1.0 m one, walks 45 degrees and not 50, and rounds a wall at its radius.
JAGE_TEST(profile, a_person_climbs_walks_and_keeps_its_radius) {
    const nav::TileSet steps = bake("steps");
    const std::unique_ptr<nav::Mesh> m = mesh_of(steps);
    Vec3 corners[64];
    const nav::PathResult low = m->find_path(Vec3{10, 0, 8}, Vec3{24, 0.9f, 8}, nav::NavQuery{}, corners);
    const nav::PathResult high = m->find_path(Vec3{10, 0, 24}, Vec3{24, 1.0f, 24}, nav::NavQuery{}, corners);
    const nav::PathResult r45 = m->find_path(Vec3{30, 0, 40}, Vec3{48, 6, 40}, nav::NavQuery{}, corners);
    const float rise50 = static_cast<float>(std::tan(50.0 / 180.0 * 3.14159265358979323846) * 6.0);
    const nav::PathResult r50 = m->find_path(Vec3{30, 0, 56}, Vec3{48, rise50, 56}, nav::NavQuery{}, corners);
    std::printf("    0.9 m step %d/%d, 1.0 m step %d/%d, 45 degrees %d/%d, 50 degrees %d/%d (status/partial)\n", static_cast<int>(low.status), low.partial, static_cast<int>(high.status), high.partial,
                static_cast<int>(r45.status), r45.partial, static_cast<int>(r50.status), r50.partial);
    JAGE_CHECK(low.status == nav::NavStatus::Complete && !low.partial);
    JAGE_CHECK(high.status == nav::NavStatus::NoPath && high.partial);
    JAGE_CHECK(r45.status == nav::NavStatus::Complete && !r45.partial);
    JAGE_CHECK(r50.status == nav::NavStatus::NoPath && r50.partial);

    const nav::TileSet wall = bake("wall");
    const std::unique_ptr<nav::Mesh> w = mesh_of(wall);
    const nav::PathResult round = w->find_path(Vec3{8, 0, 8}, Vec3{88, 0, 8}, nav::NavQuery{}, corners);
    JAGE_CHECK(round.status == nav::NavStatus::Complete && !round.partial);
    // the corners pass the wall's end (x 47 to 49, z to 24) no nearer than the radius and within a metre
    double nearest = 1e9;
    for (std::uint32_t i = 0; i < round.corners; ++i) {
        const double dx = std::max({47.0 - static_cast<double>(corners[i].x), 0.0, static_cast<double>(corners[i].x) - 49.0});
        const double dz = std::max(0.0, static_cast<double>(corners[i].z) - 24.0);
        if (static_cast<double>(corners[i].z) > 20) nearest = std::min(nearest, std::sqrt(dx * dx + dz * dz));
    }
    std::printf("    %u corners round the wall, nearest %.3f m from its end\n", round.corners, nearest);
    JAGE_CHECK(nearest >= 0.39 && nearest <= 1.0);
}

// Failure classes: each refusal names its reason and changes nothing.
JAGE_TEST(refusals, every_refusal_names_its_reason) {
    std::string error;
    nav::NavSettings s;
    s.profiles.push_back(nav::NavProfile{});
    s.profiles[0].tile = 30;
    JAGE_CHECK(!nav::validate(s, 512, error) && error.find("does not divide") != std::string::npos);
    s.profiles[0].tile = 64;
    JAGE_CHECK(!nav::validate(s, 512, error) && error.find("more than 255") != std::string::npos);
    std::printf("    %s\n", error.c_str());
    // a layer base that is no stack, and one past the 16 382 graph chunks the stable ids hold
    nav::BakeTriangles g;
    JAGE_CHECK(d::reference_scene("floor", g));
    const nav::NavSettings plain;
    std::vector<nav::BakedTile> baked;
    const std::vector<nav::TileKey> keys = nav::tiles_touched(nav::profile_of(plain, 0), g);
    JAGE_CHECK(!nav::bake_tiles(plain, 0, g, keys, baked, error, 1, nullptr, 65) && error.find("no stack") != std::string::npos);
    JAGE_CHECK(!nav::bake_tiles(plain, 0, g, keys, baked, error, 1, nullptr, (nav::kMaxGraphChunks + 1) * nav::kLayersPerStack));
    JAGE_CHECK(nav::bake_tiles(plain, 0, g, keys, baked, error, 1, nullptr, nav::kMaxGraphChunks * nav::kLayersPerStack) && !baked.empty() && baked[0].layer == nav::kMaxGraphChunks * nav::kLayersPerStack);

    const nav::TileSet floor = bake("floor");
    std::vector<std::uint8_t> bytes = nav::write_tile_set(floor);
    bytes[4] = 99;
    nav::TileSet back;
    JAGE_CHECK(!nav::read_tile_set(bytes, back, error) && error.find("format") != std::string::npos);
    bytes = nav::write_tile_set(floor);
    bytes.resize(bytes.size() - 8);
    JAGE_CHECK(!nav::read_tile_set(bytes, back, error));

    const std::unique_ptr<nav::Mesh> m = mesh_of(floor);
    JAGE_CHECK(!m->add_tile_copy(floor.profiles[0].tiles[0].mesh_data, error) && error.find("already") != std::string::npos);
    Vec3 corners[8];
    const nav::PathResult off = m->find_path(Vec3{-50, 0, -50}, Vec3{10, 0, 10}, nav::NavQuery{}, corners);
    JAGE_CHECK(off.status == nav::NavStatus::NoMesh && off.corners == 0);

    // a search out of nodes returns its partial path
    const nav::TileSet bridge = bake("bridge");
    const std::unique_ptr<nav::Mesh> b = mesh_of(bridge);
    nav::NavQuery few;
    few.max_nodes = 3;
    Vec3 many[64];
    const nav::PathResult cut = b->find_path(Vec3{4, 0, 4}, Vec3{92, 0, 92}, few, many);
    std::printf("    out of nodes: status %d partial %d, %u corners\n", static_cast<int>(cut.status), cut.partial, cut.corners);
    JAGE_CHECK(cut.status == nav::NavStatus::Complete && cut.partial && cut.corners >= 2);

    // a straight path of two corners into a span of two fits: not truncated; into one it is
    const std::unique_ptr<nav::Mesh> f = mesh_of(floor);
    Vec3 two[2], one[1];
    const nav::PathResult fit = f->find_path(Vec3{4, 0, 4}, Vec3{20, 0, 20}, nav::NavQuery{}, two);
    const nav::PathResult over = f->find_path(Vec3{4, 0, 4}, Vec3{20, 0, 20}, nav::NavQuery{}, one);
    std::printf("    exact fit: %u corners truncated %d; one short: %u corners truncated %d\n", fit.corners, fit.truncated, over.corners, over.truncated);
    JAGE_CHECK(fit.corners == 2 && !fit.truncated && over.corners == 1 && over.truncated);
    // a node budget past the field's range is clamped, not reserved
    nav::NavQuery huge;
    huge.max_nodes = 0xffffffffu;
    JAGE_CHECK(f->find_path(Vec3{4, 0, 4}, Vec3{60, 0, 60}, huge, two).status == nav::NavStatus::Complete);
#ifndef NDEBUG
    // a Recast or Detour assert reaches core::emit, not C's assert
    JAGE_CHECK(rcAssertFailGetCustom() != nullptr && dtAssertFailGetCustom() != nullptr);
#else
    std::printf("    asserts: compiled out under NDEBUG, the Debug presets check the handlers\n");
#endif
}

namespace {

// a 64 m floor with a block across it: from z 20 the route south of it is far shorter than the one north
nav::TileSet two_routes(const nav::NavSettings& settings, bool south_area) {
    nav::BakeTriangles g;
    d::add_quad(g, {0, 0, 0}, {0, 0, 64}, {64, 0, 64}, {64, 0, 0});
    d::add_box(g, {30, 0, 12}, {34, 3, 60});
    if (south_area) g.volumes.push_back(nav::BakeVolume{{{20, 0, 0}, {20, 0, 12}, {44, 0, 12}, {44, 0, 0}}, -1, 2, 5});
    nav::TileSet set;
    set.settings_hash = nav::settings_hash(settings);
    set.profiles.resize(1);
    set.profiles[0].profile = nav::profile_of(settings, 0);
    std::string error;
    const std::vector<nav::TileKey> keys = nav::tiles_touched(set.profiles[0].profile, g);
    JAGE_CHECK(nav::bake_tiles(settings, 0, g, keys, set.profiles[0].tiles, error));
    return set;
}

}  // namespace

// A file's tile whose box Detour would quantize past an unsigned short is refused by the reader (tools/fuzz/seeds/navigation_tile_set).
JAGE_TEST(refusals, a_tile_whose_box_does_not_quantize_to_16_bits_is_refused) {
    const nav::TileSet floor = bake("floor");
    nav::TileSet back;
    std::string error;
    JAGE_CHECK(nav::read_tile_set(nav::write_tile_set(floor), back, error));
    const auto refused = [&](float dtMeshHeader::*field, int k, float value) {
        nav::TileSet bad = floor;
        std::vector<std::uint8_t>& data = bad.profiles[0].tiles[0].mesh_data;
        dtMeshHeader h;
        std::memcpy(&h, data.data(), sizeof h);
        if (field != nullptr) h.*field = value;
        else h.bmin[k] = value;
        std::memcpy(data.data(), &h, sizeof h);
        const bool read = nav::read_tile_set(nav::write_tile_set(bad), back, error);
        std::printf("    %s\n", read ? "read" : error.c_str());
        return !read && error.find("16-bit") != std::string::npos && back.profiles.empty();
    };
    JAGE_CHECK(refused(nullptr, 0, -2.658456e36f));
    JAGE_CHECK(refused(nullptr, 1, 1000.0f));
    JAGE_CHECK(refused(&dtMeshHeader::bvQuantFactor, 0, 1e30f));
    JAGE_CHECK(refused(&dtMeshHeader::bvQuantFactor, 0, -1.0f));
}

JAGE_TEST(refusals, a_polygon_with_an_empty_or_unbounded_detail_mesh_is_refused) {
    const nav::TileSet floor = bake("floor");
    nav::TileSet back;
    std::string error;
    JAGE_CHECK(nav::read_tile_set(nav::write_tile_set(floor), back, error));
    const auto align4 = [](std::size_t n) { return (n + 3) & ~std::size_t{3}; };

    // Empty detail mesh (triCount = 0): Detour's closestPointOnDetailEdges would dereference null in dtVlerp.
    {
        nav::TileSet bad = floor;
        std::vector<std::uint8_t>& data = bad.profiles[0].tiles[0].mesh_data;
        dtMeshHeader h;
        std::memcpy(&h, data.data(), sizeof h);
        const std::size_t detail_off = align4(sizeof(dtMeshHeader)) + align4(12u * static_cast<std::size_t>(h.vertCount)) +
                                       align4(sizeof(dtPoly) * static_cast<std::size_t>(h.polyCount)) + align4(sizeof(dtLink) * static_cast<std::size_t>(h.maxLinkCount));
        dtPolyDetail pd;
        std::memcpy(&pd, data.data() + detail_off, sizeof pd);
        pd.triCount = 0;
        std::memcpy(data.data() + detail_off, &pd, sizeof pd);
        const bool read = nav::read_tile_set(nav::write_tile_set(bad), back, error);
        std::printf("    empty detail: %s\n", read ? "read" : error.c_str());
        JAGE_CHECK(!read && error.find("empty detail mesh") != std::string::npos && back.profiles.empty());
    }

    // Detail mesh whose triangles carry no DT_DETAIL_EDGE_BOUNDARY bit: closestPointOnDetailEdges<true> would dereference null.
    {
        nav::TileSet bad = floor;
        std::vector<std::uint8_t>& data = bad.profiles[0].tiles[0].mesh_data;
        dtMeshHeader h;
        std::memcpy(&h, data.data(), sizeof h);
        const std::size_t tris_off = align4(sizeof(dtMeshHeader)) + align4(12u * static_cast<std::size_t>(h.vertCount)) +
                                     align4(sizeof(dtPoly) * static_cast<std::size_t>(h.polyCount)) + align4(sizeof(dtLink) * static_cast<std::size_t>(h.maxLinkCount)) +
                                     align4(sizeof(dtPolyDetail) * static_cast<std::size_t>(h.detailMeshCount)) + align4(12u * static_cast<std::size_t>(h.detailVertCount));
        for (int t = 0; t < h.detailTriCount; ++t) data[tris_off + static_cast<std::size_t>(t) * 4 + 3] = 0;
        const bool read = nav::read_tile_set(nav::write_tile_set(bad), back, error);
        std::printf("    no boundary edge: %s\n", read ? "read" : error.c_str());
        JAGE_CHECK(!read && error.find("no boundary edge") != std::string::npos && back.profiles.empty());
    }

    // Vertex coordinate large enough to overflow float squared distances in dtDistancePtSegSqr2D.
    {
        nav::TileSet bad = floor;
        std::vector<std::uint8_t>& data = bad.profiles[0].tiles[0].mesh_data;
        const std::size_t verts_off = align4(sizeof(dtMeshHeader));
        const float huge = 1.0e20f;
        std::memcpy(data.data() + verts_off, &huge, sizeof huge);
        const bool read = nav::read_tile_set(nav::write_tile_set(bad), back, error);
        std::printf("    huge vertex: %s\n", read ? "read" : error.c_str());
        JAGE_CHECK(!read && error.find("distance range") != std::string::npos && back.profiles.empty());
    }
}

JAGE_TEST(refusals, a_tile_edge_must_span_at_least_one_voxel) {
    nav::TileSet set = bake("floor");
    nav::NavProfile& profile = set.profiles[0].profile;
    nav::TileSet back;
    std::string error;
    for (const float edge : {6.061143e-39f, profile.cell * 1.0e-7f}) {
        profile.tile = edge;
        auto bytes = nav::write_tile_set(set);
        nav::TileSetView view;
        JAGE_CHECK(!nav::view_tile_set(bytes, view, error) && error.find("at least one voxel") != std::string::npos);
        JAGE_CHECK(!nav::read_tile_set(bytes, back, error) && back.profiles.empty() && error.find("at least one voxel") != std::string::npos);
        std::printf("    %s\n", error.c_str());
    }
    profile.tile = profile.cell;
    JAGE_CHECK(nav::validate(nav::settings_of(set), 0, error));
}

JAGE_TEST(refusals, tile_and_query_coordinates_must_fit_the_grid) {
    const nav::TileSet set = bake("floor");
    auto settings = nav::settings_of(set);
    auto& p = settings.profiles[0];
    std::string error;
    p.snap.z = 0x1p31f * p.tile;
    JAGE_CHECK(!nav::validate(settings, 0, error) && error.find("snap box") != std::string::npos);
    p = set.profiles[0].profile;
    p.radius = std::numeric_limits<float>::max();
    JAGE_CHECK(!nav::validate(settings, 0, error) && error.find("255") != std::string::npos);
    const auto mesh = mesh_of(set);
    nav::NavHit hit;
    JAGE_CHECK(!mesh->sample(Vec3{0x1p31f * p.tile, 0, 4}, nav::NavQuery{}, hit));
    JAGE_CHECK(!mesh->sample(Vec3{4, 0, -std::numeric_limits<float>::max()}, nav::NavQuery{}, hit));
    nav::NavQuery query;
    query.extents.x = std::numeric_limits<float>::max();
    query.extents.y = query.extents.z = 2;
    JAGE_CHECK(!mesh->sample(Vec3{4, 0, 4}, query, hit));
    JAGE_CHECK(mesh->sample(Vec3{4, 0, 4}, nav::NavQuery{}, hit));
}

JAGE_TEST(refusals, queries_refuse_points_beyond_detour_distance_range) {
    const nav::TileSet set = bake("floor");
    const auto mesh = mesh_of(set);
    nav::NavHit hit;
    JAGE_CHECK(mesh->sample(Vec3{4, 0, 4}, nav::NavQuery{}, hit));
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    const Vec3 bad_points[] = {{1.0e20f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0e20f}, {0.0f, 1.0e20f, 0.0f}, {nan, 0.0f, 0.0f}, {inf, 0.0f, 0.0f}};
    const std::uint64_t corridor[] = {hit.polygon.value};
    Vec3 corners[4] = {};
    std::uint64_t visited[4] = {};
    for (const Vec3 pt : bad_points) {
        Vec3 out{};
        float y = 0.0f;
        nav::RayResult ray;
        std::uint32_t count = 0;
        JAGE_CHECK(!mesh->closest_point(hit.polygon, pt, out));
        JAGE_CHECK(!mesh->height(hit.polygon, pt, y));
        JAGE_CHECK(mesh->corridor_corners(hit.point, pt, corridor, corners) == 0);
        JAGE_CHECK(mesh->corridor_corners(pt, hit.point, corridor, corners) == 0);
        JAGE_CHECK(!mesh->raycast(hit.point, pt, nav::NavQuery{}, ray));
        JAGE_CHECK(!mesh->move_along(hit.polygon, hit.point, pt, nav::NavQuery{}, out, visited, count));
        const nav::PathResult path = mesh->find_path(hit.point, pt, nav::NavQuery{}, corners);
        JAGE_CHECK(path.status == nav::NavStatus::NoMesh && path.corners == 0);
    }
    Vec3 on_poly{};
    float h = 0.0f;
    JAGE_CHECK(mesh->closest_point(hit.polygon, hit.point, on_poly));
    JAGE_CHECK(mesh->height(hit.polygon, hit.point, h));
    JAGE_CHECK(mesh->corridor_corners(hit.point, Vec3{6, 0, 6}, corridor, corners) > 0);
}

// Queries run on any thread: the jobs that meet a world without a mesh share its one warning, and no race under the thread sanitizer.
JAGE_TEST(refusals, many_jobs_on_a_world_without_a_mesh_share_one_warning) {
    const jage::jobs::ScopedStart pool(4);
    jage::ecs::World w;
    const std::uint64_t warnings = jage::core::diagnostic_counts().warning;
    std::atomic<std::uint32_t> answers_without_mesh{0};
    jage::jobs::Counter done;
    jage::jobs::ParallelForDesc d;
    d.name = "nav-no-mesh";
    d.subsystem = "test";
    d.count = 256;
    d.batch = 1;
    d.fn = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            Vec3 corners[4];
            if (nav::find_path(w, Vec3{1, 0, 1}, Vec3{2, 0, 2}, nav::NavQuery{}, corners).status == nav::NavStatus::NoMesh) answers_without_mesh.fetch_add(1, std::memory_order_relaxed);
        }
    };
    d.signal = &done;
    jage::jobs::parallel_for(std::move(d));
    jage::jobs::wait(done);
    JAGE_CHECK(answers_without_mesh.load() == 256);
    JAGE_CHECK(jage::core::diagnostic_counts().warning == warnings + 1);
}

JAGE_TEST(refusals, build_mesh_tile_never_emits_a_tile_read_tile_set_refuses) {
    const nav::TileSet floor = bake("floor");
    const nav::NavProfile profile = floor.profiles[0].profile;
    const nav::BakedTile& src = floor.profiles[0].tiles[0];
    // Shift the uncompressed TileCacheLayerHeader bmin past kMaxDistanceCoord: build_mesh_tile must refuse instead of emitting a tile read_tile_set rejects.
    std::vector<std::uint8_t> shifted_layer = src.layer_data;
    dtTileCacheLayerHeader lh;
    std::memcpy(&lh, shifted_layer.data(), sizeof lh);
    lh.bmin[0] = 1.0e16f;
    lh.bmax[0] = 1.0e16f + profile.tile;
    std::memcpy(shifted_layer.data(), &lh, sizeof lh);
    std::vector<std::uint8_t> built_mesh;
    std::uint32_t built_polys = 0;
    std::string error;
    const bool built = nav::build_mesh_tile(profile, shifted_layer, built_mesh, built_polys, error);
    std::printf("    shifted layer build_mesh_tile -> built=%d err=%s\n", built ? 1 : 0, built ? "ok" : error.c_str());
    if (built) {
        nav::TileSet bad = floor;
        bad.profiles[0].tiles[0].layer_data = shifted_layer;
        bad.profiles[0].tiles[0].mesh_data = built_mesh;
        bad.profiles[0].tiles[0].polygons = built_polys;
        nav::TileSet back;
        std::string read_err;
        const bool read = nav::read_tile_set(nav::write_tile_set(bad), back, read_err);
        std::printf("    read_tile_set on built tile -> read=%d err=%s\n", read ? 1 : 0, read ? "ok" : read_err.c_str());
    }
    JAGE_CHECK(!built && built_mesh.empty() && built_polys == 0 && error.find("distance range") != std::string::npos);
    // Far-origin oblique geometry round-trips through bake_tiles, write_tile_set, read_tile_set and queries.
    nav::NavSettings settings;
    nav::NavProfile far_p = profile;
    far_p.edge_error = 4.0f;
    settings.profiles.push_back(far_p);
    for (const float origin : {16384.0f, 65536.0f}) {
        nav::BakeTriangles g;
        const Vec3 a{origin + 4.0f, 0.0f, origin + 4.0f}, b{origin + 17.0f, 0.0f, origin + 7.0f}, c{origin + 8.0f, 0.0f, origin + 18.0f};
        const auto pt = [&](float u, float v) {
            const float w = 1.0f - u - v;
            const float y = 3.6f * (u * v * (0.4f + u) + v * w * (0.4f + v) + w * u * (0.4f + w)) - 12.0f * u * v * w;
            return Vec3{w * a.x + u * b.x + v * c.x, y, w * a.z + u * b.z + v * c.z};
        };
        for (int i = 0; i < 8; ++i) {
            for (int j = 0; j < 8 - i; ++j) {
                const float u0 = static_cast<float>(i) / 8.0f, u1 = static_cast<float>(i + 1) / 8.0f;
                const float v0 = static_cast<float>(j) / 8.0f, v1 = static_cast<float>(j + 1) / 8.0f;
                const auto push = [&](Vec3 p0, Vec3 p1, Vec3 p2) {
                    const std::uint32_t base = static_cast<std::uint32_t>(g.vertices.size());
                    g.vertices.push_back(p0); g.vertices.push_back(p1); g.vertices.push_back(p2);
                    g.indices.push_back(base); g.indices.push_back(base + 1); g.indices.push_back(base + 2);
                };
                push(pt(u0, v0), pt(u0, v1), pt(u1, v0));
                if (i + j + 1 < 8) push(pt(u1, v0), pt(u0, v1), pt(u1, v1));
            }
        }
        std::vector<nav::BakedTile> tiles;
        JAGE_CHECK(nav::bake_tiles(settings, 0, g, nav::tiles_touched(far_p, g), tiles, error, 1) && !tiles.empty());
        nav::TileSet set;
        set.settings_hash = nav::settings_hash(settings);
        set.profiles.push_back({far_p, std::move(tiles)});
        nav::TileSet back;
        JAGE_CHECK(nav::read_tile_set(nav::write_tile_set(set), back, error) && !back.profiles.empty());
        const auto mesh = mesh_of(back);
        nav::NavHit hit;
        JAGE_CHECK(mesh->sample(Vec3{origin + 9.5f, 0.5f, origin + 9.5f}, nav::NavQuery{}, hit));
        Vec3 cp{};
        float h = 0.0f;
        JAGE_CHECK(mesh->closest_point(hit.polygon, hit.point, cp) && mesh->height(hit.polygon, hit.point, h));
    }
}

JAGE_TEST(refusals, repair_detail_meshes_falls_back_to_fan_for_empty_or_unbounded_polygons) {
    // Two polygons: quad (poly 0, healthy with 1 extra interior detail vertex) and triangle (poly 1, corrupted with empty or zero-boundary detail mesh).
    unsigned short verts[5 * 3] = {0, 0, 0, 10, 0, 0, 10, 0, 10, 0, 0, 10, 20, 0, 5};
    unsigned short polys[2 * DT_VERTS_PER_POLYGON * 2];
    std::fill_n(polys, std::size(polys), DT_TILECACHE_NULL_IDX);
    // poly 0: quad 0-1-2-3 with neighbour 1 on edge 1-2
    polys[0] = 0; polys[1] = 1; polys[2] = 2; polys[3] = 3;
    polys[DT_VERTS_PER_POLYGON + 0] = 0x800fu; polys[DT_VERTS_PER_POLYGON + 1] = 1; polys[DT_VERTS_PER_POLYGON + 2] = 0x800fu; polys[DT_VERTS_PER_POLYGON + 3] = 0x800fu;
    // poly 1: triangle 1-4-2 with neighbour 0 on edge 2-1
    const int p1 = DT_VERTS_PER_POLYGON * 2;
    polys[p1 + 0] = 1; polys[p1 + 1] = 4; polys[p1 + 2] = 2;
    polys[p1 + DT_VERTS_PER_POLYGON + 0] = 0x800fu; polys[p1 + DT_VERTS_PER_POLYGON + 1] = 0x800fu; polys[p1 + DT_VERTS_PER_POLYGON + 2] = 0;
    unsigned char areas[2] = {nav::kWalkableArea, nav::kWalkableArea};
    unsigned short flags[2] = {1, 1};
    dtTileCachePolyMesh pmesh{};
    pmesh.nvp = DT_VERTS_PER_POLYGON;
    pmesh.nverts = 5;
    pmesh.npolys = 2;
    pmesh.verts = verts;
    pmesh.polys = polys;
    pmesh.areas = areas;
    pmesh.flags = flags;

    const auto make_tile = [&](const rcPolyMeshDetail& dm) {
        dtNavMeshCreateParams params{};
        params.verts = pmesh.verts; params.vertCount = pmesh.nverts;
        params.polys = pmesh.polys; params.polyAreas = pmesh.areas; params.polyFlags = pmesh.flags;
        params.polyCount = pmesh.npolys; params.nvp = DT_VERTS_PER_POLYGON;
        params.detailMeshes = dm.meshes; params.detailVerts = dm.verts; params.detailVertsCount = dm.nverts;
        params.detailTris = dm.tris; params.detailTriCount = dm.ntris;
        params.walkableHeight = 2.0f; params.walkableRadius = 0.4f; params.walkableClimb = 0.9f;
        params.cs = 0.25f; params.ch = 0.1f; params.buildBvTree = true;
        params.bmin[0] = 0.0f; params.bmin[1] = 0.0f; params.bmin[2] = 0.0f;
        params.bmax[0] = 32.0f; params.bmax[1] = 2.0f; params.bmax[2] = 32.0f;
        unsigned char* nav_data = nullptr;
        int nav_size = 0;
        std::vector<std::uint8_t> out;
        if (dtCreateNavMeshData(&params, &nav_data, &nav_size)) {
            out = nav::detail::relayout_links(std::span<const std::uint8_t>(nav_data, static_cast<std::size_t>(nav_size)));
            dtFree(nav_data);
        }
        return out;
    };

    for (const bool zero_tris : {true, false}) {
        rcPolyMeshDetail* dm = rcAllocPolyMeshDetail();
        JAGE_CHECK(dm != nullptr);
        if (dm == nullptr) return;
        dm->nmeshes = 2;
        dm->nverts = 5 + 3;  // poly 0: 4 corners + 1 interior vert; poly 1: 3 corners
        dm->ntris = zero_tris ? 4 : 5;
        dm->meshes = static_cast<unsigned int*>(rcAlloc(sizeof(unsigned int) * 8, RC_ALLOC_PERM));
        dm->verts = static_cast<float*>(rcAlloc(sizeof(float) * 24, RC_ALLOC_PERM));
        dm->tris = static_cast<unsigned char*>(rcAlloc(sizeof(unsigned char) * static_cast<std::size_t>(dm->ntris) * 4, RC_ALLOC_PERM));
        // poly 0 healthy: 5 verts (4 corners + 1 interior center at (1.25, 0.3, 1.25)), 4 boundary triangles
        dm->meshes[0] = 0; dm->meshes[1] = 5; dm->meshes[2] = 0; dm->meshes[3] = 4;
        // poly 1 defective: either 0 triangles or 1 triangle with flags == 0
        dm->meshes[4] = 5; dm->meshes[5] = 3; dm->meshes[6] = 4; dm->meshes[7] = zero_tris ? 0u : 1u;
        const float vinit[24] = {0, 0, 0, 2.5f, 0, 0, 2.5f, 0, 2.5f, 0, 0, 2.5f, 1.25f, 0.3f, 1.25f,
                                 2.5f, 0, 0, 5.0f, 0, 1.25f, 2.5f, 0, 2.5f};
        std::memcpy(dm->verts, vinit, sizeof vinit);
        const unsigned char t0[16] = {0, 1, 4, DT_DETAIL_EDGE_BOUNDARY, 1, 2, 4, DT_DETAIL_EDGE_BOUNDARY,
                                      2, 3, 4, DT_DETAIL_EDGE_BOUNDARY, 3, 0, 4, DT_DETAIL_EDGE_BOUNDARY};
        std::memcpy(dm->tris, t0, sizeof t0);
        if (!zero_tris) {
            dm->tris[16] = 0; dm->tris[17] = 1; dm->tris[18] = 2; dm->tris[19] = 0;
        }
        const std::vector<std::uint8_t> before = make_tile(*dm);
        const char* before_why = nav::detail::tile_mesh_defect(before);
        JAGE_CHECK(before_why != nullptr && std::string(before_why).find(zero_tris ? "empty detail mesh" : "no boundary edge") != std::string::npos);

        std::uint32_t repaired = 0;
        JAGE_CHECK(nav::detail::repair_detail_meshes(pmesh, *dm, repaired) && repaired == 1);
        const std::vector<std::uint8_t> after = make_tile(*dm);
        JAGE_CHECK(!after.empty() && nav::detail::tile_mesh_defect(after) == nullptr);
        // Round-trip through write_tile_set / read_tile_set and verify queries on both polygons (poly 0 keeps its interior height 0.3 m).
        const nav::NavSettings settings;
        nav::TileSet set;
        set.settings_hash = nav::settings_hash(settings);
        nav::BakedTile tile;
        tile.polygons = 2;
        tile.mesh_data = after;
        set.profiles.push_back({nav::profile_of(settings, 0), {tile}});
        nav::TileSet back;
        std::string err;
        JAGE_CHECK(nav::read_tile_set(nav::write_tile_set(set), back, err) && back.profiles.size() == 1);
        const auto mesh = mesh_of(back);
        nav::NavHit h0, h1;
        JAGE_CHECK(mesh->sample(Vec3{1.25f, 0.2f, 1.25f}, nav::NavQuery{}, h0));
        JAGE_CHECK(mesh->sample(Vec3{3.5f, 0.0f, 1.25f}, nav::NavQuery{}, h1));
        Vec3 cp0{}, cp1{};
        float y0 = 0.0f, y1 = 0.0f;
        JAGE_CHECK(mesh->closest_point(h0.polygon, Vec3{1.25f, 0.2f, 1.25f}, cp0) && mesh->height(h0.polygon, Vec3{1.25f, 0.2f, 1.25f}, y0) && std::fabs(y0 - 0.3f) < 0.01f);
        JAGE_CHECK(mesh->closest_point(h1.polygon, Vec3{3.5f, 0.0f, 1.25f}, cp1) && mesh->height(h1.polygon, Vec3{3.5f, 0.0f, 1.25f}, y1));
        rcFreePolyMeshDetail(dm);
    }
}

// A bake that is stopped ends before its next tile and keeps none.
JAGE_TEST(refusals, a_bake_that_is_stopped_keeps_no_tile) {
    nav::WorldGeometry world;
    d::add_quad(world.profiles.emplace_back(), {0, 0, 0}, {0, 0, 64}, {96, 0, 64}, {96, 0, 0});
    for (const bool stopped : {true, false}) {
        const std::atomic<bool> stop{stopped};
        nav::TileSet set;
        std::vector<nav::MissingTile> missing;
        std::string error;
        const bool baked = nav::bake_world_tiles(world, set, missing, error, &stop);
        const std::size_t tiles = set.profiles.empty() ? 0 : set.profiles[0].tiles.size();
        std::printf("    stopped %d: baked %d, %zu tiles, %s\n", stopped, baked, tiles, error.c_str());
        JAGE_CHECK(baked != stopped && missing.empty() && (tiles == 0) == stopped && error.empty() != stopped);
    }
}

// Acceptance: a tile with more floors over each other than a stack holds is left out and named; the others bake and a path goes round it.
JAGE_TEST(refusals, a_tile_with_too_many_floors_is_left_out_alone) {
    nav::BakeTriangles g;
    d::add_quad(g, {0, 0, 0}, {0, 0, 64}, {96, 0, 64}, {96, 0, 0});
    for (int i = 1; i <= 70; ++i) {
        const float y = 2.5f * static_cast<float>(i);
        d::add_quad(g, {44, y, 12}, {44, y, 18}, {50, y, 18}, {50, y, 12});
    }
    const nav::NavSettings settings;
    nav::TileSet set;
    set.settings_hash = nav::settings_hash(settings);
    set.profiles.resize(1);
    set.profiles[0].profile = nav::profile_of(settings, 0);
    const std::vector<nav::TileKey> keys = nav::tiles_touched(set.profiles[0].profile, g);
    std::string error;
    JAGE_CHECK(!nav::bake_tiles(settings, 0, g, keys, set.profiles[0].tiles, error) && error.find("tile 1,0") != std::string::npos && error.find("71 layers") != std::string::npos);
    std::vector<nav::MissingTile> missing;
    JAGE_CHECK(nav::bake_tiles(settings, 0, g, keys, set.profiles[0].tiles, error, 1, &missing));
    std::printf("    %zu tiles baked, %zu missing: %s\n", set.profiles[0].tiles.size(), missing.size(), missing.empty() ? "" : missing[0].reason.c_str());
    JAGE_CHECK(missing.size() == 1 && missing[0].tile == (nav::TileKey{1, 0}) && set.profiles[0].tiles.size() == 5);
    const std::unique_ptr<nav::Mesh> m = mesh_of(set);
    Vec3 corners[16];
    const nav::PathResult r = m->find_path(Vec3{8, 0, 8}, Vec3{88, 0, 8}, {}, corners);
    float round = 0;
    for (std::uint32_t i = 0; i < r.corners; ++i) round = std::max(round, corners[i].z);
    JAGE_CHECK(r.status == nav::NavStatus::Complete && !r.partial && round >= 32);
}

// Acceptance: the area costs and the node budget of the world's NavSettings row reach its meshes; areas change no tile.
JAGE_TEST(profile, the_world_settings_area_costs_reach_its_meshes) {
    nav::link_navigation_components();
    const nav::TileSet set = two_routes(nav::NavSettings{}, true);
    jage::ecs::World w;
    std::string error;
    JAGE_CHECK(nav::load_tile_set(w, set, error));
    Vec3 corners[64];
    const auto south = [&] {
        const nav::PathResult r = nav::find_path(w, Vec3{4, 0, 20}, Vec3{60, 0, 20}, nav::NavQuery{}, corners);
        bool s = false;
        for (std::uint32_t i = 0; i < r.corners; ++i) s = s || corners[i].z < 12;
        return r.status == nav::NavStatus::Complete && s;
    };
    const bool cheap = south();
    const jage::ecs::Entity e = w.create();
    nav::NavSettings costly;
    costly.areas.push_back(nav::NavArea{5, {}, {10, 10, 10, 10, 10, 10, 10, 10}});
    costly.max_nodes = 100;
    JAGE_CHECK(w.set(e, costly));
    JAGE_CHECK(nav::load_tile_set(w, set, error));
    const bool dear = south();
    std::printf("    area 5 at cost 1: south %d; at cost 10 from the world's row: south %d\n", cheap, dear);
    JAGE_CHECK(cheap && !dear);
}

// Acceptance: ground 1.2 m under a water surface has no polygon at the large-world game's 1.155 m, ground 1.1 m under it has.
JAGE_TEST(profile, ground_deeper_than_the_swim_depth_has_no_polygon) {
    nav::NavSettings s;
    s.profiles.push_back(nav::NavProfile{});
    s.profiles[0].max_water_depth = 1.155f;
    nav::BakeTriangles g;
    d::add_quad(g, {0, 0, 0}, {0, 0, 64}, {64, 0, 64}, {64, 0, 0});
    const auto water = [&](float x0, float x1, float y) { g.water.insert(g.water.end(), {Vec3{x0, y, 8}, Vec3{x0, y, 56}, Vec3{x1, y, 56}, Vec3{x0, y, 8}, Vec3{x1, y, 56}, Vec3{x1, y, 8}}); };
    water(4, 28, 1.2f);
    water(36, 60, 1.1f);
    std::vector<nav::BakedTile> tiles;
    std::string error;
    const nav::NavProfile p = nav::profile_of(s, 0);
    JAGE_CHECK(nav::bake_tiles(s, 0, g, nav::tiles_touched(p, g), tiles, error));
    std::unique_ptr<nav::Mesh> m = nav::Mesh::create(s, 0, 16, error);
    JAGE_CHECK(m != nullptr);
    for (const nav::BakedTile& t : tiles) JAGE_CHECK(m->add_tile_copy(t.mesh_data, error));
    nav::NavQuery tight;
    tight.extents = Vec3{0.5f, 1, 0.5f};
    nav::NavHit deep, shallow, dry;
    const bool at_deep = m->sample(Vec3{16, 0, 32}, tight, deep), at_shallow = m->sample(Vec3{48, 0, 32}, tight, shallow), at_dry = m->sample(Vec3{32, 0, 60}, tight, dry);
    std::printf("    1.2 m under: polygon %d; 1.1 m under: polygon %d; dry: polygon %d\n", at_deep, at_shallow, at_dry);
    JAGE_CHECK(!at_deep && at_shallow && at_dry);
}

// Acceptance: a world holds a mesh per agent profile: the gap beside the wall lets a person through and not a giant.
JAGE_TEST(profile, a_wide_profile_does_not_pass_the_gap_a_narrow_one_passes) {
    nav::NavSettings s;
    s.profiles.resize(2);
    s.profiles[1].radius = 4.5f;
    nav::BakeTriangles g;
    JAGE_CHECK(d::reference_scene("wall", g));
    nav::TileSet set;
    set.settings_hash = nav::settings_hash(s);
    std::string error;
    for (std::uint32_t p = 0; p < 2; ++p) {
        nav::TileSetProfile one;
        one.profile = nav::profile_of(s, p);
        JAGE_CHECK(nav::bake_tiles(s, p, g, nav::tiles_touched(one.profile, g), one.tiles, error));
        set.profiles.push_back(std::move(one));
    }
    jage::ecs::World w;
    JAGE_CHECK(nav::load_tile_set(w, set, error) && nav::stats(w).profiles == 2);
    Vec3 corners[64];
    nav::NavQuery q;
    const nav::PathResult narrow = nav::find_path(w, Vec3{20, 0, 8}, Vec3{76, 0, 8}, q, corners);
    q.profile = 1;
    const nav::PathResult wide = nav::find_path(w, Vec3{20, 0, 8}, Vec3{76, 0, 8}, q, corners);
    std::printf("    through the 8 m gap: radius 0.4 status %d partial %d, radius 4.5 status %d partial %d\n", static_cast<int>(narrow.status), narrow.partial, static_cast<int>(wide.status), wide.partial);
    JAGE_CHECK(narrow.status == nav::NavStatus::Complete && !narrow.partial && wide.status == nav::NavStatus::NoPath);
}

// Failure class: a river over a cave left no ground in the cave, because its surface was held against every floor of the column.
JAGE_TEST(profile, rock_between_a_floor_and_the_water_keeps_the_floor_dry) {
    nav::NavSettings s;
    s.profiles.push_back(nav::NavProfile{});
    s.profiles[0].max_water_depth = 1.155f;
    nav::BakeTriangles g;
    const auto level = [&](float y) { d::add_quad(g, {0, y, 0}, {0, y, 64}, {64, y, 64}, {64, y, 0}); };
    level(0);
    level(10);
    const auto water = [&](float x0, float x1, float y) { g.water.insert(g.water.end(), {Vec3{x0, y, 4}, Vec3{x0, y, 60}, Vec3{x1, y, 60}, Vec3{x0, y, 4}, Vec3{x1, y, 60}, Vec3{x1, y, 4}}); };
    water(4, 60, 70);
    water(40, 60, 3);
    std::vector<nav::BakedTile> tiles;
    std::string error;
    const nav::NavProfile p = nav::profile_of(s, 0);
    JAGE_CHECK(nav::bake_tiles(s, 0, g, nav::tiles_touched(p, g), tiles, error));
    std::unique_ptr<nav::Mesh> m = nav::Mesh::create(s, 0, 16, error);
    JAGE_CHECK(m != nullptr);
    for (const nav::BakedTile& t : tiles) JAGE_CHECK(m->add_tile_copy(t.mesh_data, error));
    nav::NavQuery tight;
    tight.extents = Vec3{0.5f, 1, 0.5f};
    nav::NavHit hit;
    const bool hall = m->sample(Vec3{20, 0, 32}, tight, hit), pool = m->sample(Vec3{50, 0, 32}, tight, hit), bed = m->sample(Vec3{20, 10, 32}, tight, hit);
    std::printf("    under a lake 60 m deep: its bed %d, the hall under the bed %d, the hall's pool %d\n", bed, hall, pool);
    JAGE_CHECK(hall && !pool && !bed);
}

// Failure class: a point far over or beside the ground has no polygon in its box, and a point that is not finite is refused by every query.
JAGE_TEST(refusals, a_box_that_misses_the_ground_finds_no_polygon) {
    const nav::TileSet floor = bake("floor");
    const std::unique_ptr<nav::Mesh> m = mesh_of(floor);
    nav::NavHit hit;
    const bool over = m->sample(Vec3{10, 70, 10}, nav::NavQuery{}, hit), under = m->sample(Vec3{10, -70, 10}, nav::NavQuery{}, hit), near = m->sample(Vec3{10, 3, 10}, nav::NavQuery{}, hit);
    std::printf("    70 m over the floor %d, 70 m under %d, 3 m over %d\n", over, under, near);
    JAGE_CHECK(!over && !under && near);
    // a triangle of ground: the far corner of its bounds has no polygon within half a metre
    nav::BakeTriangles g;
    g.vertices = {Vec3{0, 0, 0}, Vec3{0, 0, 30}, Vec3{30, 0, 0}};
    g.indices = {0, 1, 2};
    g.areas = {nav::kWalkableArea};
    const nav::NavSettings plain;
    std::vector<nav::BakedTile> tiles;
    std::string error;
    JAGE_CHECK(nav::bake_tiles(plain, 0, g, nav::tiles_touched(nav::NavProfile{}, g), tiles, error));
    const std::unique_ptr<nav::Mesh> half = nav::Mesh::create(plain, 0, 4, error);
    for (const nav::BakedTile& b : tiles) JAGE_CHECK(half->add_tile_copy(b.mesh_data, error));
    nav::NavQuery tight;
    tight.extents = Vec3{0.5f, 1, 0.5f};
    const bool beside = half->sample(Vec3{20, 0, 20}, tight, hit);
    std::printf("    beside the triangle within half a metre: %d at (%.2f, %.2f)\n", beside, static_cast<double>(hit.point.x), static_cast<double>(hit.point.z));
    JAGE_CHECK(!beside && half->sample(Vec3{5, 0, 5}, tight, hit));
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    Vec3 corners[8];
    nav::RayResult ray;
    for (const Vec3 bad : {Vec3{nan, 0, 10}, Vec3{10, inf, 10}, Vec3{10, 0, -inf}}) {
        JAGE_CHECK(!m->sample(bad, nav::NavQuery{}, hit));
        JAGE_CHECK(m->find_path(bad, Vec3{20, 0, 20}, nav::NavQuery{}, corners).status == nav::NavStatus::NoMesh);
        JAGE_CHECK(m->find_path(Vec3{20, 0, 20}, bad, nav::NavQuery{}, corners).status == nav::NavStatus::NoMesh);
        JAGE_CHECK(!m->raycast(Vec3{20, 0, 20}, bad, nav::NavQuery{}, ray));
    }
}
