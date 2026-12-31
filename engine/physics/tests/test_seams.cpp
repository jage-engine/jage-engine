// Terrain seams: 16-bit heightfields with the neighbours' apron decode shared samples alike, and nothing touches an apron triangle (manual 35).
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/test/test.hpp"

namespace p = jage::physics;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {

constexpr std::uint32_t kSamples = 33;  // 32 m chunks of 1 m quads
constexpr float kChunk = 32;
using Height = std::function<float(float x, float z)>;

// Chunk (cx, cz) of a world of 32 m chunks: its heights from `h` over world metres, with the apron when asked.
struct Tile {
    std::vector<float> heights;
    std::vector<std::uint8_t> holes, apron_holes;
    p::StaticBlockDesc desc;
};
Tile tile(std::uint32_t chunk, std::uint32_t cx, std::uint32_t cz, const Height& h, bool apron, std::uint32_t span = 1, float lo = -100, float hi = 100) {
    Tile t;
    const std::uint32_t samples = (kSamples - 1) * span + 1, a = apron ? p::kTerrainApron : 0, m = samples + 2 * a;
    for (std::uint32_t j = 0; j < m; ++j)
        for (std::uint32_t i = 0; i < m; ++i)
            t.heights.push_back(h(static_cast<float>(cx) * kChunk + static_cast<float>(i) - static_cast<float>(a), static_cast<float>(cz) * kChunk + static_cast<float>(j) - static_cast<float>(a)));
    t.desc.chunk = chunk;
    t.desc.origin = {static_cast<float>(cx) * kChunk, 0, static_cast<float>(cz) * kChunk};
    t.desc.terrain.stable_id = 0x4000'1000u + chunk;
    t.desc.terrain.samples = samples;
    t.desc.terrain.spacing = 1;
    t.desc.terrain.origin = t.desc.origin;
    t.desc.terrain.heights = t.heights;
    t.desc.terrain.apron = a;
    t.desc.terrain.min_height = lo;
    t.desc.terrain.max_height = hi;
    return t;
}

bool commit(e::World& w, std::vector<Tile>& tiles) {
    std::vector<p::PreparedBlock> prepared(tiles.size());
    std::string error;
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        tiles[i].desc.terrain.heights = tiles[i].heights;
        tiles[i].desc.terrain.holes = tiles[i].holes;
        tiles[i].desc.terrain.apron_holes = tiles[i].apron_holes;
        if (!p::prepare_static_block(tiles[i].desc, prepared[i], error)) { std::printf("prepare: %s\n", error.c_str()); return false; }
    }
    return p::commit_static_blocks(w, prepared, error);
}

e::Entity ball(e::World& w, p::Vec3 at, p::Vec3 velocity, float radius) {
    const e::Entity b = w.create<Transform, p::RigidBody, p::Collider>();
    w.get<Transform>(b)->position = at;
    p::RigidBody& rb = *w.get<p::RigidBody>(b);
    rb.linear_velocity = velocity;
    // rolling without slip about the axis across the motion
    rb.angular_velocity = {velocity.z / radius, 0, -velocity.x / radius};
    rb.linear_damping = rb.angular_damping = 0;
    rb.allow_sleep = false;
    p::Collider& c = *w.get<p::Collider>(b);
    c.shape = p::ShapeKind::Sphere;
    c.size = {2 * radius, 2 * radius, 2 * radius};
    return b;
}

// A tile's hole bits with quads x0 to x1 and z0 to z1 cut.
std::vector<std::uint8_t> cut_quads(std::uint32_t x0, std::uint32_t x1, std::uint32_t z0, std::uint32_t z1) {
    std::vector<std::uint8_t> cut(32 * 32, 0);
    for (std::uint32_t z = z0; z <= z1; ++z)
        for (std::uint32_t x = x0; x <= x1; ++x) cut[z * 32 + x] = 1;
    std::vector<std::uint8_t> bits = jage::scene::holes_bytes(32, cut);
    bits.erase(bits.begin(), bits.begin() + 16);
    return bits;
}

// Each tile's apron holes from the holes of its neighbours in a grid `side` tiles wide, tile c at (c % side, c / side).
void apron_holes(std::vector<Tile>& tiles, std::uint32_t side, const std::function<const std::vector<std::uint8_t>*(std::uint32_t)>& holes_of) {
    for (Tile& t : tiles) {
        const std::int64_t cx = t.desc.chunk % side, cz = t.desc.chunk / side;
        std::span<const std::uint8_t> n[9];
        for (std::int64_t dz = -1; dz <= 1; ++dz)
            for (std::int64_t dx = -1; dx <= 1; ++dx) {
                const std::int64_t x = cx + dx, z = cz + dz;
                if ((dx == 0 && dz == 0) || x < 0 || z < 0 || x >= side || z >= side) continue;
                if (const std::vector<std::uint8_t>* h = holes_of(static_cast<std::uint32_t>(z * side + x))) n[(dz + 1) * 3 + dx + 1] = *h;
            }
        p::terrain_apron_holes(kSamples, n, t.apron_holes);
    }
}

float ridge(float x, float) { return 10.0f - std::tan(20.0f * 3.14159265f / 180.0f) * std::fabs(x - kChunk); }

// the deepest a sphere of radius r at (x, y) reaches into the ridge's profile, by the closest point of the profile 1 mm apart
float ridge_penetration(float x, float y, float r) {
    float best = 1e9f;
    for (float px = x - 2 * r; px <= x + 2 * r; px += 0.001f) best = std::min(best, std::hypot(px - x, ridge(px, 0) - y));
    return r - best;
}

struct Crossing { float jump = 0, loss = 0; };
// A ball rolling along +x across the border x = 32 of chunks 0 to 2, against the same roll over one tile spanning the three chunks:
// the largest difference of their vertical velocities per step and the speed the border run lacks at the end, 2 m past the border.
Crossing crossing(const Height& h, bool apron, float speed, float radius, float slope) {
    std::vector<float> vy[2], v[2];
    for (int run = 0; run < 2; ++run) {
        e::World w;
        std::string error;
        JAGE_CHECK(p::reserve_static_blocks(w, 3, 1, error));
        std::vector<Tile> tiles;
        if (run == 0) for (std::uint32_t c = 0; c < 3; ++c) tiles.push_back(tile(c, c, 0, h, apron));
        else tiles.push_back(tile(0, 0, 0, h, apron, 3));
        JAGE_CHECK(commit(w, tiles));
        const float c = std::cos(slope), s = std::sin(slope), x0 = kChunk - std::max(8.0f, speed);
        const e::Entity b = ball(w, {x0 + s * radius, h(x0, 16.37f) + c * radius, 16.37f}, {speed * c, -speed * s, 0}, radius);
        for (int i = 0; i < 600 && w.get_read<Transform>(b)->position.x < kChunk + 2; ++i) {
            p::step(w, 1.0f / 60);
            const p::Vec3 lv = w.get_read<p::RigidBody>(b)->linear_velocity;
            vy[run].push_back(lv.y);
            v[run].push_back(std::sqrt(lv.x * lv.x + lv.y * lv.y + lv.z * lv.z));
        }
        p::release(w);
    }
    Crossing out;
    const std::size_t n = std::min(vy[0].size(), vy[1].size());
    JAGE_CHECK(n > 30);
    for (std::size_t i = 0; i < n; ++i) out.jump = std::max(out.jump, std::fabs(vy[0][i] - vy[1][i]));
    out.loss = (v[1][n - 1] - v[0][n - 1]) / v[1][n - 1];
    return out;
}

}  // namespace

// on a 20 degree ridge along the border both slopes carry the sphere, so it sinks no deeper than the slop, resting on the
// apex or rolling off it on either tile's quads (a rule that dropped a tile's own border quads lets it fall through)
JAGE_TEST(seams, a_sphere_resting_on_a_ridge_at_the_border_stays_within_the_penetration_slop) {
    p::link_physics_components();
    for (const bool apron : {true, false})
        for (const float r : {0.25f, 0.5f})
            for (const float off : {-0.3f, 0.0f, 0.3f}) {
                e::World w;
                std::string error;
                JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error));
                std::vector<Tile> tiles = {tile(0, 0, 0, ridge, apron), tile(1, 1, 0, ridge, apron)};
                JAGE_CHECK(commit(w, tiles));
                const e::Entity b = ball(w, {kChunk + off, ridge(kChunk + off, 16) + r / std::cos(20.0f * 3.14159265f / 180.0f) + 0.05f, 16}, {0, 0, 0}, r);
                float deepest = -1;
                const int steps = off == 0 ? 300 : 60, settle = off == 0 ? 30 : 10;
                for (int i = 0; i < steps; ++i) {
                    p::step(w, 1.0f / 60);
                    const p::Vec3 at = w.get_read<Transform>(b)->position;
                    if (i >= settle) deepest = std::max(deepest, ridge_penetration(at.x, at.y, r));
                }
                const p::Vec3 at = w.get_read<Transform>(b)->position;
                std::printf("ridge, apron %s, radius %.2f, %+.1f m off the apex: deepest %.4f m after the first %d steps, at x %.4f y %.4f\n", apron ? "on" : "off", static_cast<double>(r), static_cast<double>(off),
                            static_cast<double>(deepest), settle, static_cast<double>(at.x), static_cast<double>(at.y));
                if (apron) JAGE_CHECK(deepest <= 0.02f);
                p::release(w);
            }
}

JAGE_TEST(seams, a_rolling_sphere_crosses_a_border_as_it_crosses_ground_inside_a_chunk) {
    p::link_physics_components();
    const float slope = 3.0f * 3.14159265f / 180.0f;
    const Height flat = [](float, float) { return 1.0f; };
    const Height plane = [slope](float x, float) { return 20.0f - std::tan(slope) * x; };
    float worst[2] = {}, loss[2] = {};
    for (const bool apron : {true, false})
        for (const float r : {0.25f, 0.5f})
            for (const float speed : {2.0f, 5.0f, 10.0f, 20.0f})
                for (int g = 0; g < 2; ++g) {
                    const Crossing c = crossing(g == 0 ? flat : plane, apron, speed, r, g == 0 ? 0.0f : slope);
                    std::printf("%s, apron %s, radius %.2f, %4.1f m/s: vertical velocity jump %.5f m/s, speed loss %+.5f %%\n", g == 0 ? "flat " : "slope", apron ? "on " : "off", static_cast<double>(r),
                                static_cast<double>(speed), static_cast<double>(c.jump), static_cast<double>(c.loss * 100));
                    worst[apron ? 0 : 1] = std::max(worst[apron ? 0 : 1], c.jump);
                    loss[apron ? 0 : 1] = std::max(loss[apron ? 0 : 1], c.loss);
                }
    std::printf("worst with the apron: %.5f m/s, %.5f %%; without: %.5f m/s, %.5f %%\n", static_cast<double>(worst[0]), static_cast<double>(loss[0] * 100), static_cast<double>(worst[1]), static_cast<double>(loss[1] * 100));
    JAGE_CHECK(worst[0] <= 0.01f && loss[0] <= 0.001f);
    JAGE_CHECK(worst[1] > 0.01f || loss[1] > 0.001f);
}

JAGE_TEST(seams, no_ray_sweep_overlap_or_move_touches_an_apron_triangle) {
    p::link_physics_components();
    const Height hill = [](float x, float z) { return 2.0f + 0.05f * x + 0.02f * z; };
    e::World w;
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error));
    std::vector<Tile> first = {tile(0, 0, 0, hill, true)};
    JAGE_CHECK(commit(w, first));
    // x 33.3 lies in chunk 0's apron; with chunk 1 absent nothing is there
    p::Hit h;
    JAGE_CHECK(!p::raycast(w, {33.3f, 20, 16.4f}, {0, -1, 0}, 40, h));
    JAGE_CHECK(p::raycast_all(w, {33.3f, 20, 16.4f}, {0, -1, 0}, 40).empty());
    p::QueryShape ball;
    ball.size = {0.5f, 0.5f, 0.5f};
    JAGE_CHECK(!p::sweep(w, ball, {33.3f, 20, 16.4f}, {0, -1, 0}, 40, h));
    JAGE_CHECK(p::overlap(w, ball, {33.3f, hill(33.3f, 16.4f), 16.4f}).empty());
    p::Hit near_hits[4];
    JAGE_CHECK(p::closest_points(w, ball, {33.3f, hill(33.3f, 16.4f) + 0.3f, 16.4f}, 0.2f, near_hits) == 0);
    p::MoveSettings ms;
    JAGE_CHECK(!p::move(w, {33.5f, hill(33.5f, 16) + 0.01f, 16}, {0, -0.2f, 0}, ms).grounded);
    JAGE_CHECK(p::raycast(w, {31.3f, 20, 16.4f}, {0, -1, 0}, 40, h) && h.stable_id == 0x4000'1000u && h.chunk == 0);
    std::vector<Tile> second = {tile(1, 1, 0, hill, true)};
    JAGE_CHECK(commit(w, second));
    // with chunk 1 resident its own triangle answers, once
    JAGE_CHECK(p::raycast(w, {33.3f, 20, 16.4f}, {0, -1, 0}, 40, h) && h.stable_id == 0x4000'1001u && h.chunk == 1);
    const std::vector<p::Hit> all = p::raycast_all(w, {33.3f, 20, 16.4f}, {0, -1, 0}, 40);
    JAGE_CHECK(all.size() == 1 && all[0].stable_id == 0x4000'1001u);
    JAGE_CHECK(p::sweep(w, ball, {31.3f, 20, 16.4f}, {0, -1, 0}, 40, h) && h.stable_id == 0x4000'1000u);
    const std::vector<p::Hit> over = p::overlap(w, ball, {33.3f, hill(33.3f, 16.4f), 16.4f});
    JAGE_CHECK(over.size() == 1 && over[0].stable_id == 0x4000'1001u);
    JAGE_CHECK(p::closest_points(w, ball, {33.3f, hill(33.3f, 16.4f) + 0.3f, 16.4f}, 0.2f, near_hits) == 1 && near_hits[0].stable_id == 0x4000'1001u);
    const p::MoveResult m = p::move(w, {33.5f, hill(33.5f, 16) + 0.01f, 16}, {0, -0.2f, 0}, ms);
    JAGE_CHECK(m.grounded && m.ground_stable_id == 0x4000'1001u);
    std::vector<p::Vec3> tris;
    JAGE_CHECK(p::static_block_triangles(w, 0, tris) && tris.size() == 3u * 2 * 32 * 32);
    p::release(w);
}

// A neighbour that has not arrived: a body on the chunk's side of the border rests on it, one beyond falls until the neighbour commits.
JAGE_TEST(seams, a_body_beyond_a_border_whose_neighbour_has_not_arrived_falls_and_one_on_the_own_side_rests) {
    p::link_physics_components();
    const Height flat = [](float, float) { return 1.0f; };
    e::World w;
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error));
    std::vector<Tile> first = {tile(0, 0, 0, flat, true)};
    JAGE_CHECK(commit(w, first));
    const e::Entity inside = ball(w, {kChunk - 0.1f, 1.25f, 16}, {}, 0.25f), beyond = ball(w, {kChunk + 0.4f, 1.25f, 16}, {}, 0.25f);
    for (int i = 0; i < 30; ++i) p::step(w, 1.0f / 60);
    const float rest = w.get_read<Transform>(inside)->position.y, fell = w.get_read<Transform>(beyond)->position.y;
    std::printf("neighbour absent: the ball 0.1 m inside rests at y %.5f, the one 0.4 m beyond is at y %.5f after 0.5 s\n", static_cast<double>(rest), static_cast<double>(fell));
    JAGE_CHECK(std::fabs(rest - 1.25f) < 0.01f && fell < 0.5f);
    std::vector<Tile> second = {tile(1, 1, 0, flat, true)};
    JAGE_CHECK(commit(w, second));
    const e::Entity later = ball(w, {kChunk + 0.4f, 1.25f, 20}, {}, 0.25f);
    for (int i = 0; i < 30; ++i) p::step(w, 1.0f / 60);
    JAGE_CHECK(std::fabs(w.get_read<Transform>(later)->position.y - 1.25f) < 0.01f);
    p::release(w);
}

// Jolt wakes nothing on an add: a body asleep where a neighbour's block arrives is woken by the commit and leaves its ground.
JAGE_TEST(seams, a_body_asleep_where_a_neighbour_arrives_is_woken_by_its_commit) {
    p::link_physics_components();
    const Height step = [](float x, float) { return x > kChunk ? 1.0f + (x - kChunk) * 4.0f : 1.0f; };
    e::World w;
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error));
    std::vector<Tile> first = {tile(0, 0, 0, step, true)};
    JAGE_CHECK(commit(w, first));
    const e::Entity b = ball(w, {kChunk - 0.1f, 1.25f, 16}, {}, 0.25f);
    w.get<p::RigidBody>(b)->allow_sleep = true;
    for (int i = 0; i < 180; ++i) p::step(w, 1.0f / 60);
    const p::BodyState before = p::body_state(w, b);
    JAGE_CHECK(before.sleeping && std::fabs(before.position.y - 1.25f) < 0.01f);
    // chunk 1's slope rises into the ball's overhang
    std::vector<Tile> second = {tile(1, 1, 0, step, true)};
    JAGE_CHECK(commit(w, second));
    for (int i = 0; i < 30; ++i) p::step(w, 1.0f / 60);
    const p::BodyState after = p::body_state(w, b);
    const float moved = std::hypot(after.position.x - before.position.x, after.position.y - before.position.y);
    std::printf("asleep at x %.4f y %.4f; 0.5 s after the neighbour's commit at x %.4f y %.4f, moved %.4f m\n", static_cast<double>(before.position.x), static_cast<double>(before.position.y),
                static_cast<double>(after.position.x), static_cast<double>(after.position.y), static_cast<double>(moved));
    JAGE_CHECK(moved > 0.01f);
    p::release(w);
}

JAGE_TEST(seams, a_ray_or_a_ball_through_a_cut_quad_meets_no_terrain) {
    p::link_physics_components();
    const Height flat = [](float, float) { return 1.0f; };
    e::World w;
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 1, 1, error));
    std::vector<Tile> tiles = {tile(0, 0, 0, flat, true)};
    std::vector<std::uint8_t> cut(32 * 32, 0);
    for (std::uint32_t z = 10; z < 14; ++z)
        for (std::uint32_t x = 5; x < 11; ++x) cut[z * 32 + x] = 1;
    tiles[0].holes = jage::scene::holes_bytes(32, cut);
    tiles[0].holes.erase(tiles[0].holes.begin(), tiles[0].holes.begin() + 16);
    JAGE_CHECK(commit(w, tiles));
    p::Hit h;
    JAGE_CHECK(!p::raycast(w, {7.5f, 10, 11.5f}, {0, -1, 0}, 20, h) && p::raycast_all(w, {5.1f, 10, 13.9f}, {0, -1, 0}, 20).empty());
    JAGE_CHECK(p::raycast(w, {4.9f, 10, 11.5f}, {0, -1, 0}, 20, h) && h.stable_id == 0x4000'1000u);
    const e::Entity falls = ball(w, {8, 1.3f, 12}, {}, 0.25f), rests = ball(w, {2, 1.3f, 12}, {}, 0.25f);
    for (int i = 0; i < 30; ++i) p::step(w, 1.0f / 60);
    JAGE_CHECK(w.get_read<Transform>(falls)->position.y < 0.5f && std::fabs(w.get_read<Transform>(rests)->position.y - 1.25f) < 0.01f);
    std::vector<p::Vec3> tris;
    JAGE_CHECK(p::static_block_triangles(w, 0, tris) && tris.size() == 3u * 2 * (32 * 32 - 24));
    p::release(w);
}

// A capsule on a lip above a 60 degree cliff stands on the plateau's face beside the edge, whether the lip is a border or inside a chunk.
JAGE_TEST(seams, a_capsule_on_a_lip_at_a_border_stands_as_on_a_lip_inside_a_chunk) {
    p::link_physics_components();
    p::MoveResult at[2];
    for (int k = 0; k < 2; ++k) {
        const float lip = k == 0 ? 16.0f : kChunk;
        const Height cliff = [lip](float x, float) { return x < lip ? 10.0f - (lip - x) * std::tan(60.0f * 3.14159265f / 180.0f) : 10.0f; };
        e::World w;
        std::string error;
        JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error));
        std::vector<Tile> tiles = {tile(0, 0, 0, cliff, true), tile(1, 1, 0, cliff, true)};
        JAGE_CHECK(commit(w, tiles));
        p::MoveSettings ms;
        at[k] = p::move(w, {lip - 0.32f, 10.02f, 16}, {0, -0.1f, 0}, ms);
        std::printf("lip %s: grounded %d, normal (%.4f, %.4f, %.4f), ground %016llx\n", k == 0 ? "inside chunk 0" : "at the border", at[k].grounded ? 1 : 0, static_cast<double>(at[k].ground_normal.x),
                    static_cast<double>(at[k].ground_normal.y), static_cast<double>(at[k].ground_normal.z), static_cast<unsigned long long>(at[k].ground_stable_id));
        p::release(w);
    }
    JAGE_CHECK(at[0].grounded && at[1].grounded == at[0].grounded && std::fabs(at[1].ground_normal.y - at[0].ground_normal.y) < 1e-4f);
}

// A capsule walks out of a hole onto its 0.2 m rim as onto a box ledge: a 6 x 4 hole's rim edges are active, and in a hole one quad
// wide a sweep takes the cast's own normal.
JAGE_TEST(seams, a_capsule_steps_out_of_a_cut_hole_onto_its_rim_as_onto_a_box_ledge) {
    p::link_physics_components();
    p::Vec3 end[3][2];
    for (int hole = 0; hole < 3; ++hole)
        for (int diag = 0; diag < 2; ++diag) {
            if (hole == 2 && diag != 0) continue;
            e::World w;
            std::string error;
            JAGE_CHECK(p::reserve_static_blocks(w, 1, 1, error));
            const Height flat = [hole](float, float) { return hole != 0 ? 1.0f : 0.8f; };
            std::vector<Tile> tiles = {tile(0, 0, 0, flat, true)};
            if (hole == 1) tiles[0].holes = cut_quads(5, 10, 10, 13);
            if (hole == 2) tiles[0].holes = cut_quads(5, 10, 12, 12);
            JAGE_CHECK(commit(w, tiles));
            // the floor of the hole, or the ledge beside the same floor
            const e::Entity box = w.create<Transform, p::Collider>();
            w.get<Transform>(box)->position = hole == 1 ? p::Vec3{8, 0.7f, 12} : hole == 2 ? p::Vec3{8, 0.7f, 12.5f} : p::Vec3{2.5f, 0.9f, 12};
            w.get<p::Collider>(box)->size = hole == 1 ? p::Vec3{6, 0.2f, 4} : hole == 2 ? p::Vec3{6, 0.2f, 1} : p::Vec3{5, 0.2f, 4};
            p::step(w, 1.0f / 60);
            p::MoveSettings ms;
            p::Vec3 pos{6.0f, 0.81f, hole == 2 ? 12.5f : 11.5f};
            for (int i = 0; i < 20; ++i) pos = p::move(w, pos, diag != 0 ? p::Vec3{-0.14f, -0.01f, 0.14f} : p::Vec3{-0.2f, -0.01f, 0}, ms).position;
            end[hole][diag] = pos;
            std::printf("%s, %s: after 20 moves at x %.4f y %.4f z %.4f\n", hole == 1 ? "6 x 4 hole rim" : hole == 2 ? "one-quad hole rim" : "box ledge", diag != 0 ? "diagonal" : "straight", static_cast<double>(pos.x),
                        static_cast<double>(pos.y), static_cast<double>(pos.z));
            p::release(w);
        }
    JAGE_CHECK(end[1][0].x < 4.5f && end[1][0].y > 1.0f && end[2][0].x < 4.5f && end[2][0].y > 1.0f);
    for (int diag = 0; diag < 2; ++diag) JAGE_CHECK(std::fabs(end[1][diag].x - end[0][diag].x) < 0.01f && std::fabs(end[1][diag].z - end[0][diag].z) < 0.01f);
    JAGE_CHECK(std::fabs(end[2][0].x - end[0][0].x) < 0.01f);
}

// A hole one quad wide whose last quad touches the tile border: the rim is the neighbour tile's, which knows the hole only through its
// ring of the neighbours' holes; the capsule steps out onto it as onto a box ledge, crossing the border either way.
JAGE_TEST(seams, a_capsule_steps_out_of_a_hole_ending_at_a_tile_border_onto_the_neighbours_rim) {
    p::link_physics_components();
    for (int dir = 0; dir < 2; ++dir) {
        const float sign = dir == 0 ? 1.0f : -1.0f;
        p::Vec3 end[2];
        for (int hole = 0; hole < 2; ++hole) {
            e::World w;
            std::string error;
            JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error));
            const Height flat = [hole](float, float) { return hole != 0 ? 1.0f : 0.8f; };
            std::vector<Tile> tiles = {tile(0, 0, 0, flat, true), tile(1, 1, 0, flat, true)};
            const std::vector<std::uint8_t> none;
            std::vector<std::uint8_t> cut[2] = {none, none};
            if (hole != 0) {
                cut[dir] = dir == 0 ? cut_quads(26, 31, 12, 12) : cut_quads(0, 5, 12, 12);
                tiles[static_cast<std::size_t>(dir)].holes = cut[dir];
                apron_holes(tiles, 2, [&](std::uint32_t c) { return c < 2 && !cut[c].empty() ? &cut[c] : nullptr; });
            }
            JAGE_CHECK(commit(w, tiles));
            // the hole's floor at 0.8 m, or the same ground with a box ledge to 1 m beyond the border
            const e::Entity box = w.create<Transform, p::Collider>();
            w.get<Transform>(box)->position = hole != 0 ? p::Vec3{32 - sign * 3, 0.7f, 12.5f} : p::Vec3{32 + sign * 2.5f, 0.9f, 12.5f};
            w.get<p::Collider>(box)->size = hole != 0 ? p::Vec3{6, 0.2f, 1} : p::Vec3{5, 0.2f, 4};
            p::step(w, 1.0f / 60);
            p::MoveSettings ms;
            p::Vec3 pos{32 - sign * 2, 0.81f, 12.5f};
            for (int i = 0; i < 20; ++i) pos = p::move(w, pos, p::Vec3{0.2f * sign, -0.01f, 0}, ms).position;
            end[hole] = pos;
            std::printf("%s, %s: after 20 moves at x %.4f y %.4f\n", hole != 0 ? "hole at the border" : "box ledge", dir == 0 ? "+x" : "-x", static_cast<double>(pos.x), static_cast<double>(pos.y));
            p::release(w);
        }
        JAGE_CHECK(end[1].y > 1.0f && sign * (end[1].x - 32) > 0.5f);
        JAGE_CHECK(std::fabs(end[1].x - end[0].x) < 0.01f && std::fabs(end[1].y - end[0].y) < 0.01f);
    }
}

namespace {

// Ground 1 m up with the hole cut over a box floor at 0.8 m, or ground at 0.8 m and a ledge to 1 m where the rim is: a box (edges
// rounded by Jolt's 0.05 m convex radius) or a 0.01 m plate (all but sharp). A ball rolls from the floor along x.
struct Rim {
    const char* name;
    std::vector<std::uint8_t> holes[2];
    p::Vec3 floor, floor_size;
    float start_x, z, dir, ledge_x;
};
enum class Ground { Hole, BoxLedge, PlateLedge };
// where a 0.25 m ball at 2 m/s is after 1.5 s and after 3 s
struct Rolled { p::Vec3 mid, end; };
Rolled roll(const Rim& r, Ground g) {
    e::World w;
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error));
    const bool hole = g == Ground::Hole;
    const Height flat = [hole](float, float) { return hole ? 1.0f : 0.8f; };
    std::vector<Tile> tiles = {tile(0, 0, 0, flat, true), tile(1, 1, 0, flat, true)};
    if (hole) {
        tiles[0].holes = r.holes[0];
        tiles[1].holes = r.holes[1];
        apron_holes(tiles, 2, [&](std::uint32_t c) { return c < 2 ? &r.holes[c] : nullptr; });
    }
    JAGE_CHECK(commit(w, tiles));
    const float thick = g == Ground::PlateLedge ? 0.01f : 0.2f;
    const e::Entity box = w.create<Transform, p::Collider>();
    w.get<Transform>(box)->position = hole ? r.floor : p::Vec3{r.ledge_x, 1.0f - thick / 2, 12};
    w.get<p::Collider>(box)->size = hole ? r.floor_size : p::Vec3{5, thick, 4};
    const e::Entity b = ball(w, {r.start_x, 1.05f, r.z}, {2 * r.dir, 0, 0}, 0.25f);
    Rolled out;
    for (int i = 0; i < 180; ++i) {
        p::step(w, 1.0f / 60);
        if (i == 89) out.mid = w.get_read<Transform>(b)->position;
    }
    out.end = w.get_read<Transform>(b)->position;
    p::release(w);
    return out;
}

}  // namespace

// A hole with inside samples has active rim edges: a ball rolls back as from a ledge, also at and across a border (manual 35, "Terrain
// holes"); along a corner quad and in a hole one quad wide it climbs (printed).
JAGE_TEST(seams, a_ball_rolls_back_from_a_holes_rim_as_from_a_box_ledge) {
    p::link_physics_components();
    const std::vector<std::uint8_t> none;
    const p::Vec3 floor4{6, 0.2f, 4};
    const Rim rims[] = {
        {"6 x 4 hole inside a tile", {cut_quads(5, 10, 10, 13), none}, {8, 0.7f, 12}, floor4, 8, 11.5f, -1, 2.5f},
        {"6 x 4 hole touching the border, the rim the neighbour's", {cut_quads(26, 31, 10, 13), none}, {29, 0.7f, 12}, floor4, 29, 11.5f, 1, 34.5f},
        {"6 x 4 hole across the border", {cut_quads(29, 31, 10, 13), cut_quads(0, 2, 10, 13)}, {32, 0.7f, 12}, floor4, 32, 11.5f, 1, 37.5f},
        {"6 x 4 hole, the row of its corner quad", {cut_quads(5, 10, 10, 13), none}, {8, 0.7f, 12}, floor4, 8, 13.5f, -1, 2.5f},
        {"6 x 1 hole, one quad wide", {cut_quads(5, 10, 12, 12), none}, {8, 0.7f, 12.5f}, {6, 0.2f, 1}, 8, 12.5f, -1, 2.5f},
    };
    float box_x = 0, plate_x = 0, box_mid = 0, plate_mid = 0, y = 0;
    for (std::size_t k = 0; k < std::size(rims); ++k) {
        const Rolled h = roll(rims[k], Ground::Hole), b = roll(rims[k], Ground::BoxLedge), l = roll(rims[k], Ground::PlateLedge);
        std::printf("%s: after 1.5 s / 3 s the ball is at x %.4f y %.4f / x %.4f y %.4f; box ledge x %.4f y %.4f / x %.4f y %.4f; plate ledge x %.4f y %.4f / x %.4f y %.4f\n", rims[k].name,
                    static_cast<double>(h.mid.x), static_cast<double>(h.mid.y), static_cast<double>(h.end.x), static_cast<double>(h.end.y), static_cast<double>(b.mid.x), static_cast<double>(b.mid.y),
                    static_cast<double>(b.end.x), static_cast<double>(b.end.y), static_cast<double>(l.mid.x), static_cast<double>(l.mid.y), static_cast<double>(l.end.x), static_cast<double>(l.end.y));
        if (k >= 3) continue;
        box_x = std::max(box_x, std::fabs(h.end.x - b.end.x));
        plate_x = std::max(plate_x, std::fabs(h.end.x - l.end.x));
        box_mid = std::max({box_mid, std::fabs(h.mid.x - b.mid.x), std::fabs(h.mid.y - b.mid.y)});
        plate_mid = std::max({plate_mid, std::fabs(h.mid.x - l.mid.x), std::fabs(h.mid.y - l.mid.y)});
        y = std::max({y, std::fabs(h.end.y - b.end.y), std::fabs(h.end.y - l.end.y)});
    }
    std::printf("the three holes with interior samples after 3 s: y within %.4f m of both ledges, x within %.4f m of the box ledge and %.4f m of the plate (%.4f m after 1.5 s)\n", static_cast<double>(y),
                static_cast<double>(box_x), static_cast<double>(plate_x), static_cast<double>(plate_mid));
    JAGE_CHECK(y < 0.001f && box_x < 0.001f && plate_x < 0.001f && box_mid < 0.001f && plate_mid < 0.001f);
}

// A hole across a border: no-collision border samples in both shapes, borders bit-equal, rays through it miss and through its rim hit;
// a hole one quad wide builds the uncut shape.
JAGE_TEST(seams, a_hole_across_a_border_cuts_both_shapes_alike_and_a_hole_one_quad_wide_keeps_the_uncut_shape) {
    p::link_physics_components();
    const Height hill = [](float x, float z) { return 2.0f + 0.05f * x + 0.02f * z; };
    std::vector<Tile> tiles = {tile(0, 0, 0, hill, true), tile(1, 1, 0, hill, true)};
    tiles[0].holes = cut_quads(29, 31, 10, 13);
    tiles[1].holes = cut_quads(0, 2, 10, 13);
    apron_holes(tiles, 2, [&](std::uint32_t c) { return c < 2 ? &tiles[c].holes : nullptr; });
    JAGE_CHECK(!tiles[0].apron_holes.empty() && !tiles[1].apron_holes.empty());
    std::vector<p::PreparedBlock> blocks(2);
    std::string error;
    std::vector<std::uint8_t> mask[2];
    for (std::size_t i = 0; i < 2; ++i) {
        tiles[i].desc.terrain.heights = tiles[i].heights;
        tiles[i].desc.terrain.holes = tiles[i].holes;
        tiles[i].desc.terrain.apron_holes = tiles[i].apron_holes;
        JAGE_CHECK(p::prepare_static_block(tiles[i].desc, blocks[i], error) && p::terrain_no_collision(tiles[i].desc.terrain, mask[i]));
    }
    // shape sample (x, z) of the (33 + 4)^2 grid
    const auto no_collision = [&](std::size_t i, std::uint32_t x, std::uint32_t z) { const std::size_t k = (z + 2) * 37 + x + 2; return ((mask[i][k >> 3] >> (k & 7u)) & 1u) != 0; };
    std::uint32_t inside = 0;
    for (std::uint32_t z = 0; z < 33; ++z) inside += no_collision(0, 32, z) && no_collision(1, 0, z) ? 1u : 0u;
    JAGE_CHECK(inside == 3 && no_collision(0, 32, 11) && no_collision(1, 0, 13) && !no_collision(0, 32, 10) && !no_collision(1, 0, 14));
    std::uint32_t differ = 0;
    for (std::uint32_t z = 0; z < 33; ++z) {
        float a = 0, b = 0;
        JAGE_CHECK(p::static_block_terrain_height(blocks[0], 32, z, a) && p::static_block_terrain_height(blocks[1], 0, z, b));
        differ += std::bit_cast<std::uint32_t>(a) != std::bit_cast<std::uint32_t>(b) ? 1u : 0u;
    }
    std::printf("hole across the border: %u border samples no-collision in both shapes, %u of 33 decode differently\n", inside, differ);
    JAGE_CHECK(differ == 0);
    e::World w;
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error) && p::commit_static_blocks(w, blocks, error));
    p::Hit h;
    for (const float x : {29.5f, 31.9f, 32.0f, 32.1f, 34.5f}) JAGE_CHECK(!p::raycast(w, {x, 20, 11.5f}, {0, -1, 0}, 40, h) && p::raycast_all(w, {x, 20, 13.9f}, {0, -1, 0}, 40).empty());
    JAGE_CHECK(p::raycast(w, {28.5f, 20, 12}, {0, -1, 0}, 40, h) && h.chunk == 0 && p::raycast(w, {35.5f, 20, 12}, {0, -1, 0}, 40, h) && h.chunk == 1);
    JAGE_CHECK(p::raycast(w, {31.9f, 20, 9.5f}, {0, -1, 0}, 40, h) && h.chunk == 0 && p::raycast(w, {32.1f, 20, 14.5f}, {0, -1, 0}, 40, h) && h.chunk == 1);
    p::release(w);
    // one quad wide: no sample has all four quads cut, so the saved shape is the uncut tile's
    std::vector<std::uint8_t> saved[2];
    for (std::size_t cut = 0; cut < 2; ++cut) {
        Tile t = tile(0, 0, 0, hill, true);
        if (cut != 0) t.holes = cut_quads(5, 10, 12, 12);
        t.desc.terrain.heights = t.heights;
        t.desc.terrain.holes = t.holes;
        std::vector<std::uint8_t> none;
        JAGE_CHECK(!p::terrain_no_collision(t.desc.terrain, none));
        p::PreparedBlock b;
        JAGE_CHECK(p::prepare_static_block(t.desc, b, error) && p::save_static_block(b, saved[cut], error));
    }
    JAGE_CHECK(!saved[0].empty() && saved[0] == saved[1]);
}

namespace {

struct Walk { std::uint64_t hash = 0; std::uint32_t slides = 0, moves = 0, border_moves = 0, tilted = 0, fell = 0, dipped = 0; float least = 1; };
// 300 capsules at 5 m/s over a flat 6 x 6 world of 32 m chunks for 900 steps; streamed: only chunks within one of a mover resident.
// A move held to less than half its step is a slide; holes: a 4 x 4 hole at each east border, entered and left up its far rim.
Walk walk(bool apron, bool streamed, bool holes = false) {
    const std::uint32_t side = 6;
    const Height flat = [](float, float) { return 1.0f; };
    e::World w;
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, side * side, 1, error));
    std::vector<p::Vec3> pos(300), dir(300);
    std::uint64_t state = 0x7E44A1u;
    const auto unit = [&]() { state = state * 6364136223846793005ull + 1442695040888963407ull; return static_cast<float>(state >> 40) / 16777216.0f; };
    const float extent = static_cast<float>(side) * kChunk;
    for (std::size_t a = 0; a < pos.size(); ++a) {
        pos[a] = {2 + unit() * (extent - 4), 1.2f, 2 + unit() * (extent - 4)};
        const float angle = unit() * 6.2831853f;
        dir[a] = {std::cos(angle), 0, std::sin(angle)};
    }
    std::vector<std::uint8_t> resident(side * side, 0), below(pos.size(), 0);
    const std::vector<std::uint8_t> hole = cut_quads(28, 31, 14, 17);
    p::MoveSettings ms;
    ms.statics_only = true;
    if (holes) ms.step_height = 0.7f;  // the snap takes a mover off the near rim, it meets the far one half a metre down
    const float dt = 1.0f / 30;
    Walk out;
    for (int s = 0; s < 900; ++s) {
        std::vector<std::uint8_t> wanted(side * side, streamed ? 0 : 1);
        if (streamed)
            for (const p::Vec3& q : pos) {
                const int cx = static_cast<int>(q.x / kChunk), cz = static_cast<int>(q.z / kChunk);
                for (int z = std::max(0, cz - 1); z <= std::min(static_cast<int>(side) - 1, cz + 1); ++z)
                    for (int x = std::max(0, cx - 1); x <= std::min(static_cast<int>(side) - 1, cx + 1); ++x) wanted[static_cast<std::size_t>(z) * side + static_cast<std::size_t>(x)] = 1;
            }
        std::vector<std::uint32_t> drop;
        std::vector<Tile> add;
        for (std::uint32_t c = 0; c < side * side; ++c) {
            if (wanted[c] != 0 && resident[c] == 0) add.push_back(tile(c, c % side, c / side, flat, apron));
            if (wanted[c] == 0 && resident[c] != 0) drop.push_back(c);
            resident[c] = wanted[c];
        }
        if (holes) {
            for (Tile& t : add) t.holes = hole;
            apron_holes(add, side, [&](std::uint32_t) { return &hole; });
        }
        if (!drop.empty()) JAGE_CHECK(p::remove_static_blocks(w, drop) == drop.size());
        if (!add.empty()) JAGE_CHECK(commit(w, add));
        for (std::size_t a = 0; a < pos.size(); ++a) {
            const p::Vec3 d{dir[a].x * 5 * dt, -9.81f * dt * dt, dir[a].z * 5 * dt};
            const p::MoveResult m = p::move(w, pos[a], d, ms);
            const float fx = std::fmod(m.position.x, kChunk), fz = std::fmod(m.position.z, kChunk);
            const bool border = std::min(fx, kChunk - fx) < 1 || std::min(fz, kChunk - fz) < 1;
            ++out.moves;
            out.border_moves += border ? 1u : 0u;
            const float moved = (m.position.x - pos[a].x) * (m.position.x - pos[a].x) + (m.position.z - pos[a].z) * (m.position.z - pos[a].z);
            const float ratio = std::sqrt(moved / (d.x * d.x + d.z * d.z));
            out.least = std::min(out.least, ratio);
            out.slides += ratio < 0.5f ? 1u : 0u;
            out.tilted += m.grounded && m.ground_normal.y < 0.99985f ? 1u : 0u;
            pos[a] = m.position;
            below[a] = static_cast<std::uint8_t>(below[a] | (pos[a].y < 0.95f ? 1 : 0));
            if (pos[a].x < 2 || pos[a].x > extent - 2) dir[a].x = -dir[a].x;
            if (pos[a].z < 2 || pos[a].z > extent - 2) dir[a].z = -dir[a].z;
            out.hash = jage::core::xxh64(&m.position, sizeof m.position, out.hash);
            out.hash = jage::core::xxh64(&m.ground_stable_id, sizeof m.ground_stable_id, out.hash);
        }
    }
    for (const p::Vec3& q : pos) out.fell += q.y < 0.5f ? 1u : 0u;
    for (const std::uint8_t b : below) out.dipped += b;
    p::release(w);
    return out;
}

}  // namespace

JAGE_TEST(seams, three_hundred_movers_slide_at_no_flat_border_streamed_or_all_resident) {
    p::link_physics_components();
    const std::int64_t t0 = jage::platform::monotonic_ns();
    const Walk all = walk(true, false), streamed = walk(true, true), bare = walk(false, false);
    std::printf("apron, all resident: %u slides in %u moves (%u within 1 m of a border), least travel %.4f of the step, %u ground normals over 1 degree off, hash %016llx; streamed: %u slides, hash %016llx; without the apron: %u slides, least %.4f, %u normals off; %.2f s\n",
                all.slides, all.moves, all.border_moves, static_cast<double>(all.least), all.tilted, static_cast<unsigned long long>(all.hash), streamed.slides, static_cast<unsigned long long>(streamed.hash), bare.slides, static_cast<double>(bare.least), bare.tilted,
                static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e9);
    JAGE_CHECK(all.slides == 0 && streamed.slides == 0 && all.hash == streamed.hash && all.border_moves > 10000);
    JAGE_CHECK(all.tilted == 0);
    const Walk holed = walk(true, false, true), holed_streamed = walk(true, true, true);
    std::printf("with a hole at every chunk's east border: %u of 300 movers went into a hole, %u fell through, hash %016llx all resident, %016llx streamed\n", holed.dipped, holed.fell, static_cast<unsigned long long>(holed.hash),
                static_cast<unsigned long long>(holed_streamed.hash));
    JAGE_CHECK(holed.hash == holed_streamed.hash && holed.dipped > 0 && holed.dipped == holed_streamed.dipped && holed.fell == 0 && holed_streamed.fell == 0);
}
