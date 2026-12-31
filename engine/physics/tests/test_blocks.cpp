// Static blocks: hits name the record's stable id, ids follow the chunk index, movers agree however the blocks arrive (manual 35).
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "jage/core/memory.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/test/test.hpp"

namespace jage::physics::detail {
[[nodiscard]] std::uint32_t body_id_of(ecs::World& world, ecs::Entity entity);
[[nodiscard]] std::uint32_t block_body_id(ecs::World& world, std::uint32_t chunk, std::uint32_t part);
}  // namespace jage::physics::detail

namespace p = jage::physics;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {

constexpr std::uint64_t kA = 0x4000'0001, kB = 0x4000'0002, kC = 0x4000'0003, kRock = 0x4000'0004, kTerrain = 0x4000'00FF;

p::StaticRecord box(std::uint64_t id, p::Vec3 at, p::Vec3 size, std::uint8_t layer = 0) {
    p::StaticRecord r;
    r.stable_id = id;
    r.size = size;
    r.layer = layer;
    r.matrix[9] = at.x;
    r.matrix[10] = at.y;
    r.matrix[11] = at.z;
    return r;
}

// Chunk `chunk` of a row of 16 m chunks along x: a flat terrain at y 0 and the records given.
struct Block {
    std::vector<p::StaticRecord> records;
    std::vector<float> heights;
    p::StaticBlockDesc desc;
};
Block block(std::uint32_t chunk, std::vector<p::StaticRecord> records, std::uint64_t terrain = 0) {
    Block b;
    b.records = std::move(records);
    b.heights.assign(9 * 9, 0.0f);
    b.desc.chunk = chunk;
    b.desc.origin = {static_cast<float>(chunk) * 16, 0, 0};
    b.desc.records = b.records;
    if (terrain != 0) {
        b.desc.terrain.stable_id = terrain;
        b.desc.terrain.samples = 9;
        b.desc.terrain.spacing = 2;
        b.desc.terrain.origin = {static_cast<float>(chunk) * 16, 0, 0};
        b.desc.terrain.heights = b.heights;
    }
    return b;
}

bool commit(e::World& w, const Block& b) {
    p::PreparedBlock prepared;
    std::string error;
    return p::prepare_static_block(b.desc, prepared, error) && p::commit_static_blocks(w, std::span<p::PreparedBlock>(&prepared, 1), error);
}

bool near(float a, float b, float eps) { return std::fabs(a - b) <= eps; }

}  // namespace

JAGE_TEST(blocks, rays_sweeps_overlaps_and_moves_on_a_block_name_the_records_stable_id) {
    p::link_physics_components();
    const std::vector<p::Vec3> rock = {{-1, -1, -1}, {1, -1, -1}, {0, 1, 0}, {0, -1, 1}};
    p::bind_mesh(kRock, rock, std::vector<std::uint32_t>{0, 2, 1, 0, 3, 2, 1, 2, 3, 0, 1, 3});
    e::World w;
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 4, 2, error));
    p::StaticRecord mesh = box(kRock, {13, 1, 13}, {1, 1, 1});
    mesh.shape = p::ShapeKind::Mesh;
    mesh.mesh = kRock;
    const Block b = block(1, {box(kA, {18, 0.5f, 4}, {2, 1, 2}), box(kB, {21, 0.5f, 4}, {2, 1, 2}), box(kC, {26, 0.5f, 4}, {2, 1, 2}, 2), mesh}, kTerrain);
    JAGE_CHECK(commit(w, b));
    const p::Stats s = p::stats(w);
    JAGE_CHECK(s.blocks == 1 && s.block_bodies == 3 && s.bodies == 0);
    p::Hit h;
    JAGE_CHECK(p::raycast(w, {18, 5, 4}, {0, -1, 0}, 10, h) && h.stable_id == kA && h.chunk == 1 && !h.entity.valid() && !h.body.valid() && near(h.distance, 4, 1e-4f) && !p::is_terrain_hit(w, h));
    p::QueryFilter skip;
    skip.layers = static_cast<std::uint16_t>(p::kAllLayers & ~(1u << 2));
    JAGE_CHECK(p::raycast(w, {26, 5, 4}, {0, -1, 0}, 10, h, skip) && h.stable_id == kTerrain && near(h.distance, 5, 1e-3f) && p::is_terrain_hit(w, h));
    JAGE_CHECK(p::raycast(w, {26, 5, 4}, {0, -1, 0}, 10, h) && h.stable_id == kC && !p::is_terrain_hit(w, h));
    JAGE_CHECK(p::raycast(w, {13, 5, 12.8f}, {0, -1, 0}, 10, h) && h.stable_id == kRock);
    const std::vector<p::Hit> all = p::raycast_all(w, {21, 5, 4.3f}, {0, -1, 0}, 10);
    JAGE_CHECK(all.size() == 2 && all[0].stable_id == kB && all[1].stable_id == kTerrain);
    p::QueryShape ball;
    ball.size = {1, 1, 1};
    JAGE_CHECK(p::sweep(w, ball, {14, 0.6f, 4}, {1, 0, 0}, 10, h) && h.stable_id == kA && near(h.distance, 2.5f, 1e-3f));
    p::QueryShape wide;
    wide.kind = p::QueryShapeKind::Box;
    wide.size = {6, 0.5f, 1};
    const std::vector<p::Hit> over = p::overlap(w, wide, {19.5f, 0.6f, 4});
    JAGE_CHECK(over.size() == 2 && over[0].stable_id == kA && over[1].stable_id == kB);
    p::MoveSettings ms;
    const p::MoveResult m = p::move(w, {18, 1.2f, 4}, {0, -0.5f, 0}, ms);
    JAGE_CHECK(m.grounded && m.ground_stable_id == kA && !m.ground.valid() && near(m.position.y, 1 + ms.skin, 2e-3f));
    std::vector<p::Vec3> tris;
    JAGE_CHECK(p::static_block_triangles(w, 1, tris) && tris.size() >= 3 * (2 * 8 * 8 + 12 * 3 + 4));
    const std::uint32_t chunk = 1;
    JAGE_CHECK(p::remove_static_blocks(w, std::span<const std::uint32_t>(&chunk, 1)) == 1 && !p::static_block_resident(w, 1));
    JAGE_CHECK(!p::raycast(w, {18, 5, 4}, {0, -1, 0}, 10, h) && p::stats(w).block_bodies == 0);
    p::release(w);
}

JAGE_TEST(blocks, body_ids_follow_the_chunk_index_whatever_the_arrival_order) {
    p::link_physics_components();
    std::uint64_t hashes[3] = {};
    for (int order = 0; order < 3; ++order) {
        e::World w;
        std::string error;
        const e::Entity before = w.create<Transform, p::Collider>();
        w.get<Transform>(before)->position = {0, -50, 0};
        p::sync(w);
        JAGE_CHECK(p::reserve_static_blocks(w, 3, 1, error));
        std::vector<Block> blocks;
        for (std::uint32_t c = 0; c < 3; ++c) blocks.push_back(block(c, {box(kA + 16 * c, {static_cast<float>(c) * 16 + 8, -0.5f, 0}, {16, 1, 4})}, kTerrain + 16 * c));
        if (order == 0) {
            std::vector<p::PreparedBlock> prepared(3);
            for (std::uint32_t c = 0; c < 3; ++c) JAGE_CHECK(p::prepare_static_block(blocks[c].desc, prepared[c], error));
            JAGE_CHECK(p::commit_static_blocks(w, prepared, error));
        } else if (order == 1) {
            for (const std::uint32_t c : {2u, 0u, 1u}) JAGE_CHECK(commit(w, blocks[c]));
        } else {
            for (const std::uint32_t c : {1u, 2u, 0u}) JAGE_CHECK(commit(w, blocks[c]));
            const std::uint32_t gone = 1;
            JAGE_CHECK(p::remove_static_blocks(w, std::span<const std::uint32_t>(&gone, 1)) == 1 && commit(w, blocks[1]));
        }
        // a crate slides across the borders of the three blocks
        const e::Entity crate = w.create<Transform, p::RigidBody, p::Collider>();
        w.get<Transform>(crate)->position = {2, 0.6f, 0};
        w.get<p::RigidBody>(crate)->linear_velocity = {14, 0, 0};
        w.get<p::RigidBody>(crate)->allow_sleep = false;
        for (int i = 0; i < 180; ++i) p::step(w, 1.0f / 60);
        JAGE_CHECK(w.get_read<Transform>(crate)->position.x > 17 && w.get_read<Transform>(crate)->position.y > 0.3f);
        JAGE_CHECK(p::detail::block_body_id(w, 0, 0) == ((1u << 23) | 1u) && p::detail::block_body_id(w, 2, 1) == ((1u << 23) | 6u));
        JAGE_CHECK((p::detail::body_id_of(w, before) & 0x7fffffu) == 0 && (p::detail::body_id_of(w, crate) & 0x7fffffu) == 7);
        hashes[order] = p::state_hash(w);
        p::release(w);
    }
    JAGE_CHECK(hashes[0] == hashes[1] && hashes[1] == hashes[2]);
}

JAGE_TEST(blocks, the_physics_blocks_pool_holds_a_block_as_long_as_it_lives) {
    p::link_physics_components();
    const auto held = [] {
        for (const jage::core::MemoryRow& r : jage::core::memory_report().rows) if (r.name == "physics-blocks") return r.bytes;
        return std::uint64_t{0};
    };
    const std::uint64_t before = held();
    {
        e::World w;
        std::string error;
        const Block b = block(0, {box(kA, {8, -0.5f, 0}, {16, 1, 4})}, kTerrain);
        p::PreparedBlock prepared;
        JAGE_CHECK(p::prepare_static_block(b.desc, prepared, error));
        const std::uint64_t made = held();
        JAGE_CHECK(made > before);
        JAGE_CHECK(p::reserve_static_blocks(w, 1, 1, error) && p::commit_static_blocks(w, std::span<p::PreparedBlock>(&prepared, 1), error) && held() == made);
        p::release(w);
    }
    JAGE_CHECK(held() == before);
}

JAGE_TEST(blocks, a_taken_block_leaves_the_world_and_commits_again_with_the_same_shapes) {
    p::link_physics_components();
    e::World w;
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error));
    const Block b = block(1, {box(kA, {24, -0.5f, 0}, {16, 1, 4}), box(kB, {20, 2, 2}, {1, 1, 1})}, kTerrain);
    JAGE_CHECK(commit(w, b));
    std::vector<p::Vec3> before, after;
    JAGE_CHECK(p::static_block_triangles(w, 1, before) && !before.empty());
    p::PreparedBlock taken;
    JAGE_CHECK(!p::take_static_block(w, 0, taken) && !taken.ready());
    JAGE_CHECK(p::take_static_block(w, 1, taken) && taken.ready() && taken.chunk() == 1 && taken.bodies() == 2);
    p::Hit hit;
    JAGE_CHECK(!p::static_block_resident(w, 1) && !p::raycast(w, p::Vec3{20, 10, 2}, p::Vec3{0, -1, 0}, 20, hit) && p::stats(w).block_bodies == 0);
    JAGE_CHECK(p::commit_static_blocks(w, std::span<p::PreparedBlock>(&taken, 1), error) && p::static_block_resident(w, 1));
    JAGE_CHECK(p::static_block_triangles(w, 1, after) && after.size() == before.size() && std::memcmp(after.data(), before.data(), before.size() * sizeof(p::Vec3)) == 0);
    JAGE_CHECK(p::raycast(w, p::Vec3{20, 10, 2}, p::Vec3{0, -1, 0}, 20, hit) && hit.stable_id == kB && hit.chunk == 1 && p::stats(w).block_bodies == 2);
    p::release(w);
}

JAGE_TEST(blocks, movers_give_the_same_results_resident_from_the_start_streamed_and_shuffled) {
    if (!jage::jobs::started()) jage::jobs::start(4);
    const p::BlockWalkReport all = p::run_block_walk(60, 600, 24, p::BlockArrival::AllResident);
    const p::BlockWalkReport streamed = p::run_block_walk(60, 600, 24, p::BlockArrival::Streamed);
    const p::BlockWalkReport shuffled = p::run_block_walk(60, 600, 24, p::BlockArrival::Shuffled);
    JAGE_CHECK(all.ok && streamed.ok && shuffled.ok);
    JAGE_CHECK(all.hash == streamed.hash && streamed.hash == shuffled.hash);
    JAGE_CHECK(all.max_resident == 576 && streamed.max_resident < 576 && streamed.removes > 0 && streamed.commits > streamed.max_resident && streamed.chunks_entered > 60);
    JAGE_CHECK(shuffled.commits == streamed.commits && shuffled.removes == streamed.removes);
}

JAGE_TEST(blocks, a_body_rests_on_a_block_and_falls_when_the_block_goes) {
    p::link_physics_components();
    e::World w;
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error) && commit(w, block(0, {box(kA, {8, -0.5f, 8}, {16, 1, 16})})));
    const e::Entity crate = w.create<Transform, p::RigidBody, p::Collider>();
    w.get<Transform>(crate)->position = {8, 2, 8};
    for (int i = 0; i < 240; ++i) p::step(w, 1.0f / 60);
    JAGE_CHECK(near(w.get_read<Transform>(crate)->position.y, 0.5f, 0.02f) && w.get_read<p::RigidBody>(crate)->sleeping);
    JAGE_CHECK(p::take_events(w).empty());
    const std::uint32_t chunk = 0;
    JAGE_CHECK(p::remove_static_blocks(w, std::span<const std::uint32_t>(&chunk, 1)) == 1);
    for (int i = 0; i < 30; ++i) p::step(w, 1.0f / 60);
    JAGE_CHECK(w.get_read<Transform>(crate)->position.y < -0.5f);
    p::release(w);
}

JAGE_TEST(blocks, a_floating_origin_move_maps_a_static_block_and_its_origin) {
    p::link_physics_components();
    e::World w;
    const e::Entity origin = w.create<jage::scene::SceneOrigin>();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    jage::scene::OriginWatch expected(w);
    (void)expected.moved();
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error) && commit(w, block(1, {box(kA, {18, 0.5f, 4}, {2, 1, 2})})));
    p::sync(w);
    const p::Vec3 ray{18, 5, 4}, down{0, -1, 0};
    p::Hit before;
    JAGE_CHECK(p::raycast(w, ray, down, 10, before) && before.stable_id == kA);

    w.advance_tick();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
    JAGE_CHECK(expected.moved());
    const p::Vec3 mapped_ray = expected.map(ray), mapped_down = expected.map_direction(down);
    const p::Vec3 mapped_origin = expected.map(p::Vec3{16, 0, 0});
    p::sync(w);

    p::Hit after, old;
    p::Vec3 block_origin;
    JAGE_CHECK(p::raycast(w, mapped_ray, mapped_down, 10, after) && after.stable_id == kA && near(after.distance, before.distance, 1e-3f));
    JAGE_CHECK(!p::raycast(w, ray, down, 10, old));
    JAGE_CHECK(p::static_block_origin(w, 1, block_origin) && near(block_origin.x, mapped_origin.x, 1e-3f) && near(block_origin.y, mapped_origin.y, 1e-3f) && near(block_origin.z, mapped_origin.z, 1e-3f));
    p::PreparedBlock streamed;
    JAGE_CHECK(p::take_static_block(w, 1, streamed) && p::commit_static_blocks(w, std::span<p::PreparedBlock>(&streamed, 1), error));
    JAGE_CHECK(p::raycast(w, mapped_ray, mapped_down, 10, after) && after.stable_id == kA);
    p::release(w);
}

JAGE_TEST(blocks, a_flat_worlds_block_stands_at_its_world_coordinates_wherever_the_origin_is) {
    p::link_physics_components();
    e::World w;
    const e::Entity origin = w.create<jage::scene::SceneOrigin>();
    jage::scene::SceneOrigin& so = *w.get<jage::scene::SceneOrigin>(origin);
    so.space = jage::scene::WorldSpace::Flat;
    so.ecef = {1000.0, 0, 0};
    std::string error;
    // no frame_ecef: a Flat world is authored in world coordinates
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error) && commit(w, block(1, {box(kA, {18, 0.5f, 4}, {2, 1, 2})})));
    p::sync(w);
    p::Hit hit;
    JAGE_CHECK(p::raycast(w, {18 - 1000, 5, 4}, {0, -1, 0}, 10, hit) && hit.stable_id == kA && near(hit.distance, 4, 1e-3f));
    w.advance_tick();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {-2000.0, 0, 500.0};
    p::sync(w);
    p::Vec3 block_origin;
    JAGE_CHECK(p::raycast(w, {18 + 2000, 5, 4 - 500}, {0, -1, 0}, 10, hit) && hit.stable_id == kA && near(hit.distance, 4, 1e-3f));
    JAGE_CHECK(!p::raycast(w, {18 - 1000, 5, 4}, {0, -1, 0}, 10, hit));
    JAGE_CHECK(p::static_block_origin(w, 1, block_origin) && near(block_origin.x, 16 + 2000, 1e-3f) && near(block_origin.z, -500, 1e-3f));
    p::release(w);
}

JAGE_TEST(blocks, a_block_taken_before_an_origin_move_commits_in_the_new_frame) {
    p::link_physics_components();
    e::World w;
    const e::Entity origin = w.create<jage::scene::SceneOrigin>();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    jage::scene::OriginWatch expected(w);
    (void)expected.moved();
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error) && commit(w, block(1, {box(kA, {18, 0.5f, 4}, {2, 1, 2})})));
    p::PreparedBlock taken;
    JAGE_CHECK(p::take_static_block(w, 1, taken));
    w.advance_tick();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
    JAGE_CHECK(expected.moved());
    const p::Vec3 ray = expected.map(p::Vec3{18, 5, 4});
    const p::Vec3 down = expected.map_direction(p::Vec3{0, -1, 0});
    JAGE_CHECK(p::commit_static_blocks(w, std::span<p::PreparedBlock>(&taken, 1), error));
    p::Hit hit;
    JAGE_CHECK(p::raycast(w, ray, down, 10, hit) && hit.stable_id == kA);
    p::release(w);
}

JAGE_TEST(blocks, a_block_prepared_after_an_origin_move_uses_its_authored_frame) {
    p::link_physics_components();
    e::World w;
    const e::Entity origin = w.create<jage::scene::SceneOrigin>();
    const jage::schema::Vec3d authored{6378137.0, 0, 0};
    w.get<jage::scene::SceneOrigin>(origin)->ecef = authored;
    jage::scene::OriginWatch expected(w);
    (void)expected.moved();
    w.advance_tick();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
    JAGE_CHECK(expected.moved());

    Block delayed = block(1, {box(kA, {18, 0.5f, 4}, {2, 1, 2})});
    delayed.desc.frame_ecef = authored;
    delayed.desc.has_frame = true;
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error) && commit(w, delayed));
    p::Hit hit;
    const p::Vec3 ray = expected.map(p::Vec3{18, 5, 4});
    const p::Vec3 down = expected.map_direction(p::Vec3{0, -1, 0});
    JAGE_CHECK(p::raycast(w, ray, down, 10, hit) && hit.stable_id == kA);
    p::release(w);
}

JAGE_TEST(blocks, two_origin_paths_to_the_same_frame_give_a_static_block_the_same_bits) {
    p::link_physics_components();
    p::Vec3 origins[2]{};
    std::vector<p::Vec3> triangles[2];
    for (int path = 0; path < 2; ++path) {
        e::World w;
        const e::Entity origin = w.create<jage::scene::SceneOrigin>();
        w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
        std::string error;
        JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error) && commit(w, block(1, {box(kA, {18, 0.5f, 4}, {2, 1, 2})})));
        p::sync(w);
        if (path == 1) {
            w.advance_tick();
            w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 750.0, 250.0};
            p::sync(w);
        }
        w.advance_tick();
        w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 2000.0, 0};
        p::sync(w);
        JAGE_CHECK(p::static_block_origin(w, 1, origins[path]) && p::static_block_triangles(w, 1, triangles[path]));
        p::release(w);
    }
    JAGE_CHECK(std::memcmp(&origins[0], &origins[1], sizeof origins[0]) == 0);
    JAGE_CHECK(triangles[0].size() == triangles[1].size() && std::memcmp(triangles[0].data(), triangles[1].data(), triangles[0].size() * sizeof(p::Vec3)) == 0);
}

JAGE_TEST(blocks, refusals_name_the_chunk_or_the_record) {
    p::link_physics_components();
    e::World w;
    std::string error;
    p::PreparedBlock b;
    JAGE_CHECK(p::prepare_static_block(block(0, {box(kA, {1, 0, 1}, {1, 1, 1})}).desc, b, error));
    JAGE_CHECK(!p::commit_static_blocks(w, std::span<p::PreparedBlock>(&b, 1), error) && error == "reserve_static_blocks first");
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error) && !p::reserve_static_blocks(w, 2, 1, error));
    JAGE_CHECK(!p::prepare_static_block(block(0, {box(kB, {1, 0, 1}, {1, 1, 1}), box(kA, {3, 0, 1}, {1, 1, 1})}).desc, b, error) && error.find("chunk 0 record 0000000040000001: the records are not in ascending stable id order") == 0);
    p::StaticRecord unbound = box(kA, {1, 0, 1}, {1, 1, 1});
    unbound.shape = p::ShapeKind::Mesh;
    unbound.mesh = 0x0BAD;
    JAGE_CHECK(!p::prepare_static_block(block(0, {unbound}).desc, b, error) && error.find("chunk 0 record 0000000040000001: its mesh asset is not bound") == 0);
    JAGE_CHECK(!p::prepare_static_block(block(0, {box(kA, {1, 0, 1}, {1, 1, 1}, 1), box(kB, {3, 0, 1}, {1, 1, 1}, 2)}).desc, b, error) || !p::commit_static_blocks(w, std::span<p::PreparedBlock>(&b, 1), error));
    JAGE_CHECK(error == "chunk 0 has more layer groups than the 1 reserved");
    JAGE_CHECK(p::prepare_static_block(block(5, {box(kA, {1, 0, 1}, {1, 1, 1})}).desc, b, error) && !p::commit_static_blocks(w, std::span<p::PreparedBlock>(&b, 1), error) && error == "chunk 5 is beyond the 2 reserved");
    JAGE_CHECK(commit(w, block(1, {box(kA, {17, 0, 1}, {1, 1, 1})})));
    JAGE_CHECK(p::prepare_static_block(block(1, {box(kA, {17, 0, 1}, {1, 1, 1})}).desc, b, error) && !p::commit_static_blocks(w, std::span<p::PreparedBlock>(&b, 1), error) && error == "chunk 1's block is resident already");
    p::release(w);
}

// Every record without a shape is named with its reason, whatever the order; the others build once those are gone.
JAGE_TEST(blocks, the_records_no_shape_can_be_built_from_are_all_named) {
    p::link_physics_components();
    constexpr std::uint64_t kNone = 0x4000'0011, kLine = 0x4000'0012, kGood = 0x4000'0013;
    const std::vector<p::Vec3> line = {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}}, corner = {{0, 0, 0}, {1, 0, 0}, {0, 0, 1}};
    const std::vector<std::uint32_t> one = {0, 1, 2};
    p::bind_mesh(kNone, corner, {});
    p::bind_mesh(kLine, line, one);
    p::bind_mesh(kGood, corner, one);
    std::vector<p::StaticRecord> records;
    for (const std::uint64_t mesh : {kGood, kNone, kLine, std::uint64_t{0x0BAD}, std::uint64_t{0}}) {
        p::StaticRecord r = box(kA + records.size(), {1, 0, 1}, {1, 1, 1});
        r.shape = p::ShapeKind::Mesh;
        r.mesh = mesh;
        records.push_back(r);
    }
    p::PreparedBlock b;
    std::string error;
    JAGE_CHECK(!p::prepare_static_block(block(0, records).desc, b, error));
    const std::vector<p::RejectedRecord> out = p::rejected_static_records(block(0, records).desc);
    JAGE_CHECK(out.size() == 4);
    const char* reasons[] = {"has no triangles", "no usable triangles", "is not bound", "names no mesh"};
    for (std::size_t i = 0; i < out.size() && i < 4; ++i) JAGE_CHECK(out[i].stable_id == kA + i + 1 && out[i].reason.find(reasons[i]) != std::string::npos);
    records.resize(1);
    JAGE_CHECK(p::prepare_static_block(block(0, records).desc, b, error) && p::rejected_static_records(block(0, records).desc).empty());
}

JAGE_TEST(blocks, a_saved_block_restores_with_the_same_shapes_and_hits_and_without_its_mesh_bound) {
    p::link_physics_components();
    constexpr std::uint64_t kSavedRock = 0x4000'0005;
    const std::vector<p::Vec3> rock = {{-1, -1, -1}, {1, -1, -1}, {0, 1, 0}, {0, -1, 1}};
    p::bind_mesh(kSavedRock, rock, std::vector<std::uint32_t>{0, 2, 1, 0, 3, 2, 1, 2, 3, 0, 1, 3});
    p::StaticRecord mesh = box(kSavedRock, {13, 1, 13}, {1, 1, 1});
    mesh.shape = p::ShapeKind::Mesh;
    mesh.mesh = kSavedRock;
    p::StaticRecord twin = box(kSavedRock + 1, {9, 1, 13}, {1, 1, 1});
    twin.shape = p::ShapeKind::Mesh;
    twin.mesh = kSavedRock;
    const Block b = block(1, {box(kA, {18, 0.5f, 4}, {2, 1, 2}), box(kC, {26, 0.5f, 4}, {2, 1, 2}, 2), mesh, twin}, kTerrain);
    std::string error;
    p::PreparedBlock built, again, restored;
    std::vector<std::uint8_t> saved, saved_again, resaved;
    const bool prepared = p::prepare_static_block(b.desc, built, error) && p::save_static_block(built, saved, error);
    if (!prepared) std::printf("prepare: %s\n", error.c_str());
    JAGE_CHECK(prepared);
    if (!prepared) return;
    JAGE_CHECK(p::prepare_static_block(b.desc, again, error) && p::save_static_block(again, saved_again, error) && saved == saved_again);
    // the saved bytes carry the meshes: a restore reads no binding, so records naming a mesh never bound restore too
    Block unbound = block(1, b.records, kTerrain);
    for (p::StaticRecord& r : unbound.records) if (r.shape == p::ShapeKind::Mesh) r.mesh = 0x4000'0777;
    unbound.desc.records = unbound.records;
    p::PreparedBlock refused;
    JAGE_CHECK(!p::prepare_static_block(unbound.desc, refused, error) && error.find("not bound") != std::string::npos);
    JAGE_CHECK(p::restore_static_block(unbound.desc, saved, restored, error) && restored.bodies() == built.bodies() && restored.shape_bytes() == built.shape_bytes());
    JAGE_CHECK(p::save_static_block(restored, resaved, error) && resaved == saved);
    std::vector<p::Vec3> tris[2];
    p::Hit hits[2][3];
    p::PreparedBlock* blocks[2] = {&built, &restored};
    for (int k = 0; k < 2; ++k) {
        e::World w;
        JAGE_CHECK(p::reserve_static_blocks(w, 4, 2, error) && p::commit_static_blocks(w, std::span<p::PreparedBlock>(blocks[k], 1), error));
        JAGE_CHECK(p::static_block_triangles(w, 1, tris[k]));
        JAGE_CHECK(p::raycast(w, {18, 5, 4}, {0, -1, 0}, 10, hits[k][0]) && p::raycast(w, {13, 5, 12.8f}, {0, -1, 0}, 10, hits[k][1]) && p::raycast(w, {9, 5, 12.8f}, {0, -1, 0}, 10, hits[k][2]));
        p::release(w);
    }
    JAGE_CHECK(tris[0].size() == tris[1].size() && std::memcmp(tris[0].data(), tris[1].data(), tris[0].size() * sizeof(p::Vec3)) == 0);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(hits[0][i].stable_id == hits[1][i].stable_id && hits[0][i].distance == hits[1][i].distance);
    JAGE_CHECK(hits[1][0].stable_id == kA && hits[1][1].stable_id == kSavedRock && hits[1][2].stable_id == kSavedRock + 1);
    // another physics format or another record set: refused, naming the chunk
    std::vector<std::uint8_t> other = saved;
    other[0] ^= 1;
    JAGE_CHECK(!p::restore_static_block(b.desc, other, refused, error) && error.find("chunk 1") != std::string::npos && error.find("physics format") != std::string::npos);
    const Block fewer = block(1, {box(kA, {18, 0.5f, 4}, {2, 1, 2})}, kTerrain);
    JAGE_CHECK(!p::restore_static_block(fewer.desc, saved, refused, error) && error.find("parts") != std::string::npos);
}

// A record's rotation, friction and restitution and the block's and the terrain's origins are checked as its matrix is: a zero or
// NaN quaternion normalised to NaN, and a NaN origin put NaN bounds into the broadphase.
JAGE_TEST(blocks, a_record_or_origin_that_is_not_finite_is_refused) {
    p::link_physics_components();
    std::string error;
    p::PreparedBlock b;
    p::StaticRecord turned = box(kA, {1, 0, 1}, {1, 1, 1});
    turned.rotation = p::Quat{0, 0, 0, 0};
    JAGE_CHECK(!p::prepare_static_block(block(0, {turned}).desc, b, error) && error.find("rotation, friction or restitution") != std::string::npos);
    p::StaticRecord slippery = box(kA, {1, 0, 1}, {1, 1, 1});
    slippery.friction = std::numeric_limits<float>::quiet_NaN();
    JAGE_CHECK(!p::prepare_static_block(block(0, {slippery}).desc, b, error) && error.find("chunk 0 record") == 0);
    Block lost = block(0, {box(kA, {1, 0, 1}, {1, 1, 1})});
    lost.desc.origin.x = std::numeric_limits<float>::quiet_NaN();
    JAGE_CHECK(!p::prepare_static_block(lost.desc, b, error) && error.find("origin is not finite") != std::string::npos);
    Block ground = block(0, {box(kA, {1, 0, 1}, {1, 1, 1})}, kTerrain);
    ground.desc.terrain.origin.z = std::numeric_limits<float>::infinity();
    JAGE_CHECK(!p::prepare_static_block(ground.desc, b, error) && error.find("origin is not finite") != std::string::npos);
}

JAGE_TEST(blocks, sheared_mesh_and_box_records_hit_exact_faces_and_share_cached_shapes) {
    p::link_physics_components();
    JAGE_CHECK((p::static_block_format() >> 48) == 5u);
    const std::vector<p::Vec3> cube_v = {
        {-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f},
        {-0.5f, -0.5f, 0.5f}, {0.5f, -0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f},
    };
    const std::vector<std::uint32_t> cube_i = {
        0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4,
        2, 3, 7, 2, 7, 6, 0, 4, 7, 0, 7, 3, 1, 2, 6, 1, 6, 5,
    };
    const std::uint64_t kCube = 0x4000'00A1;
    p::bind_mesh(kCube, cube_v, cube_i);
    // shear x' = x + 1.5*y: top face y=+0.5 shifts x to [+0.25, +1.25], bottom face y=-0.5 shifts x to [-1.25, -0.25]
    p::StaticRecord sm = box(kA, {2, 0.5f, 2}, {1, 1, 1});
    sm.shape = p::ShapeKind::Mesh;
    sm.mesh = kCube;
    sm.matrix[3] = 1.5f;
    p::StaticRecord sb = box(kB, {8, 0.5f, 2}, {1, 1, 1});
    sb.matrix[3] = 1.5f;
    p::StaticRecord sm_mir = box(kC, {12, 0.5f, 2}, {1, 1, 1});
    sm_mir.shape = p::ShapeKind::Mesh;
    sm_mir.mesh = kCube;
    sm_mir.matrix[0] = -1.0f;
    sm_mir.matrix[3] = 1.5f;
    e::World w;
    std::string error;
    JAGE_CHECK(p::reserve_static_blocks(w, 2, 2, error));
    JAGE_CHECK(commit(w, block(0, {sm, sb, sm_mir})));
    p::Hit h;
    // at x = 2 + 1.0 (inside sheared top [+0.25, +1.25], outside unsheared [-0.5, +0.5]), ray hits y = 1.0 with normal (0, 1, 0)
    JAGE_CHECK(p::raycast(w, {3.0f, 5.0f, 2.0f}, {0, -1, 0}, 10.0f, h) && h.stable_id == kA && near(h.point.y, 1.0f, 1e-3f) && h.normal.y > 0.99f);
    // sheared box hull hits at x = 8 + 1.0 with y = 1.0 and outward +Y normal
    JAGE_CHECK(p::raycast(w, {9.0f, 5.0f, 2.0f}, {0, -1, 0}, 10.0f, h) && h.stable_id == kB && near(h.point.y, 1.0f, 2e-3f) && h.normal.y > 0.99f);
    // mirrored + sheared mesh hits at x = 12 + 1.0 with outward +Y normal (winding flipped when det < 0)
    JAGE_CHECK(p::raycast(w, {13.0f, 5.0f, 2.0f}, {0, -1, 0}, 10.0f, h) && h.stable_id == kC && near(h.point.y, 1.0f, 1e-3f) && h.normal.y > 0.99f);
    // two sheared meshes sharing the same linear 3x3 at different translations share one cached Jolt leaf
    p::StaticRecord sm2 = sm;
    sm2.stable_id = kA + 100;
    sm2.matrix[9] = 6.0f;
    p::PreparedBlock one, two;
    JAGE_CHECK(p::prepare_static_block(block(0, {sm}).desc, one, error));
    JAGE_CHECK(p::prepare_static_block(block(0, {sm, sm2}).desc, two, error));
    JAGE_CHECK(two.shape_bytes() < one.shape_bytes() * 2);
    // 92 sheared placements (a large-world game's count, 4 distinct shear matrices across 23 placements each) vs 92 orthogonal placements
    {
        std::vector<p::StaticRecord> sh92, orth92;
        sh92.reserve(92); orth92.reserve(92);
        for (std::uint32_t i = 0; i < 92; ++i) {
            p::StaticRecord r = box(kA + 1000 + i, {static_cast<float>(i % 10) * 3.0f, 0.5f, static_cast<float>(i / 10) * 3.0f}, {1, 1, 1});
            r.shape = p::ShapeKind::Mesh;
            r.mesh = kCube;
            orth92.push_back(r);
            r.matrix[3] = 0.25f * static_cast<float>((i % 4) + 1);
            if ((i & 1u) != 0u) r.matrix[0] = -1.0f;
            sh92.push_back(r);
        }
        p::PreparedBlock b_orth, b_sh;
        const auto t0 = std::chrono::steady_clock::now();
        JAGE_CHECK(p::prepare_static_block(block(0, orth92).desc, b_orth, error));
        const auto t1 = std::chrono::steady_clock::now();
        JAGE_CHECK(p::prepare_static_block(block(0, sh92).desc, b_sh, error));
        const auto t2 = std::chrono::steady_clock::now();
        const double orth_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double sh_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        std::printf("    92 placements: orthogonal %llu bytes (%.3f ms), sheared %llu bytes (%.3f ms)\n",
                    static_cast<unsigned long long>(b_orth.shape_bytes()), orth_ms,
                    static_cast<unsigned long long>(b_sh.shape_bytes()), sh_ms);
    }
    // mirrored orthogonal mesh (det < 0, shear == 0) stays on orthogonal path and hits cleanly
    p::StaticRecord mir_orth = box(kA + 200, {20, 0.5f, 2}, {1, 1, 1});
    mir_orth.shape = p::ShapeKind::Mesh;
    mir_orth.mesh = kCube;
    mir_orth.matrix[0] = -1.0f;
    JAGE_CHECK(commit(w, block(1, {mir_orth})));
    JAGE_CHECK(p::raycast(w, {20.0f, 5.0f, 2.0f}, {0, -1, 0}, 10.0f, h) && h.stable_id == kA + 200 && near(h.point.y, 1.0f, 1e-3f) && h.normal.y > 0.99f);
    // sheared curved primitive (Sphere) warns and falls back to orthogonal decompose_rt without failing the block
    p::StaticRecord sh_sph = box(kA + 201, {30, 1.0f, 2}, {1, 1, 1});
    sh_sph.shape = p::ShapeKind::Sphere;
    sh_sph.matrix[3] = 1.5f;
    p::PreparedBlock sph_block;
    JAGE_CHECK(p::prepare_static_block(block(0, {sh_sph}).desc, sph_block, error));
    // flat/degenerate sheared box (rank < 3) is refused with an error
    p::StaticRecord flat = box(kA + 202, {40, 1.0f, 2}, {1, 1, 1});
    flat.matrix[0] = 1.0f; flat.matrix[3] = 1.0f; flat.matrix[4] = 0.0f; flat.matrix[5] = 0.0f;
    p::PreparedBlock flat_block;
    JAGE_CHECK(!p::prepare_static_block(block(0, {flat}).desc, flat_block, error) && !error.empty());
    p::release(w);
}
