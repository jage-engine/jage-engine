#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/test.hpp"

namespace jage::physics::detail {
void count_jolt_allocations();
void inside_next_jolt_allocation(std::function<void()> fn);
}  // namespace jage::physics::detail

namespace {
namespace ph = jage::physics;
namespace sc = jage::scripting;
namespace ecs = jage::ecs;
using jage::scene::Transform;

ecs::Entity box(ecs::World& w, float x, std::uint8_t layer = 0, bool trigger = false) {
    ph::link_physics_components();
    const ecs::Entity e = w.create<Transform, ph::Collider>();
    w.get<Transform>(e)->position = {x, 0, 0};
    w.get<ph::Collider>(e)->layer = layer;
    w.get<ph::Collider>(e)->trigger = trigger;
    return e;
}

JagePhysicsRayQuery ray() {
    JagePhysicsRayQuery q{};
    q.filter.layers = ph::kAllLayers;
    q.filter.flags = 7;
    q.direction_x = 1;
    q.max_distance = 8;
    return q;
}

JagePhysicsShapeQuery shape(std::uint32_t kind) {
    JagePhysicsShapeQuery q{};
    q.filter = ray().filter;
    q.shape = kind;
    q.size_x = q.size_z = 1;
    q.size_y = 2;
    q.rotation_w = 1;
    q.direction_x = 1;
    q.max_distance = 8;
    return q;
}

ph::QueryFilter only(bool statics, bool kinematics, bool dynamics, bool triggers) {
    ph::QueryFilter f;
    f.statics = statics;
    f.kinematics = kinematics;
    f.dynamics = dynamics;
    f.triggers = triggers;
    return f;
}

struct Collected { std::mutex mutex; std::vector<std::string> lines; };
void collect(const jage::core::Diagnostic& d, void* user) {
    if (d.severity < jage::core::Severity::Error) return;
    Collected& c = *static_cast<Collected*>(user);
    const std::lock_guard<std::mutex> lock(c.mutex);
    c.lines.push_back(std::string(d.subsystem) + ": " + std::string(d.message));
}

ph::QueryShape query_shape(const JagePhysicsShapeQuery& q) {
    return {static_cast<ph::QueryShapeKind>(q.shape), {q.size_x, q.size_y, q.size_z}, {q.rotation_x, q.rotation_y, q.rotation_z, q.rotation_w}};
}

void equal(float a, float b) { JAGE_CHECK(std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b)); }

void equal(const JagePhysicsHit& a, const ph::Hit& b) {
    JAGE_CHECK(a.collider == b.entity.id() && a.body == b.body.id());
    JAGE_CHECK(a.stable_id == b.stable_id && a.chunk == b.chunk);
    equal(a.distance, b.distance);
    equal(a.point_x, b.point.x); equal(a.point_y, b.point.y); equal(a.point_z, b.point.z);
    equal(a.normal_x, b.normal.x); equal(a.normal_y, b.normal.y); equal(a.normal_z, b.normal.z);
    JAGE_CHECK(a.reserved == 0 && a.reserved_end == 0);
}
}

JAGE_TEST(abi_queries, ray_batches_match_native_filters_hits_and_order) {
    ecs::World w;
    const ecs::Entity a = box(w, 2);
    const ecs::Entity b = box(w, 4, 3);
    const ecs::Entity c = box(w, 6);
    (void)box(w, 1, 0, true);
    w.add(b, ecs::type_id<ph::RigidBody>());
    w.get<ph::RigidBody>(b)->motion = ph::MotionType::Kinematic;
    const ecs::Entity body = w.create<Transform, ph::RigidBody>();
    JAGE_CHECK(ecs::set_parent(w, a, body));
    ph::sync(w);
    constexpr std::uint32_t kQueries = 11;
    std::array<JagePhysicsRayQuery, kQueries> queries;
    queries.fill(ray());
    std::array<ph::QueryFilter, kQueries> expected_filter{};
    queries[1].filter.flags = 15;
    expected_filter[1].triggers = true;
    queries[2].filter.layers = 1u << 3;
    expected_filter[2].layers = 1u << 3;
    queries[3].filter.ignore = body.id();
    queries[3].filter.ignore_also = b.id();
    expected_filter[3].ignore = body;
    expected_filter[3].ignore_also = b;
    queries[4].filter.flags = 1;
    expected_filter[4] = only(true, false, false, false);
    queries[5].filter.flags = 2;
    expected_filter[5] = only(false, true, false, false);
    queries[6].filter.flags = 4;
    expected_filter[6] = only(false, false, true, false);
    queries[7].filter.flags = 0;
    queries[8].origin_y = 10;
    queries[9].filter.layers = 0;
    queries[10].filter.layers = 1u << 5;
    expected_filter[10].layers = 1u << 5;
    std::array<JagePhysicsQueryResult, kQueries> closest{};
    std::array<std::uint8_t, kQueries> any{};
    std::array<JagePhysicsHit, kQueries * 4> hits{};
    std::array<std::uint32_t, kQueries> totals{};
    const JageApi& api = sc::api();
    JageWorld* world = sc::handle(w);
    JAGE_CHECK(api.physics_raycast_batch(world, queries.data(), kQueries, closest.data(), kQueries) == kQueries);
    JAGE_CHECK(api.physics_raycast_any_batch(world, queries.data(), kQueries, any.data(), kQueries) == kQueries);
    JAGE_CHECK(api.physics_raycast_all_batch(world, queries.data(), kQueries, hits.data(), kQueries * 4, 4, totals.data(), kQueries) == kQueries);
    for (std::size_t i = 0; i < kQueries; ++i) {
        const ph::Vec3 origin{queries[i].origin_x, queries[i].origin_y, queries[i].origin_z};
        ph::Hit expected;
        const bool found = ph::raycast(w, origin, {1, 0, 0}, 8, expected, expected_filter[i]);
        JAGE_CHECK(closest[i].found == (found ? 1u : 0u) && any[i] == closest[i].found);
        if (found) equal(closest[i].hit, expected);
        else JAGE_CHECK(closest[i].hit.collider == 0 && closest[i].hit.chunk == ph::kNoChunk && closest[i].hit.distance == 0);
        const auto all = ph::raycast_all(w, origin, {1, 0, 0}, 8, expected_filter[i]);
        JAGE_CHECK(totals[i] == all.size());
        for (std::size_t k = 0; k < all.size() && k < 4; ++k) equal(hits[i * 4 + k], all[k]);
    }
    JAGE_CHECK(closest[0].hit.collider == a.id() && closest[0].hit.body == body.id());
    JAGE_CHECK(closest[0].hit.distance == 1.5f && totals[0] == 3 && totals[1] == 4);
    JAGE_CHECK(closest[1].hit.distance == 0.5f && closest[2].hit.collider == b.id() && closest[3].hit.distance == 5.5f);
    JAGE_CHECK(closest[4].hit.collider == c.id() && closest[5].hit.collider == b.id() && closest[6].hit.collider == a.id());
    JAGE_CHECK(closest[7].found == 1 && closest[7].hit.collider == a.id() && closest[9].hit.collider == a.id());
    JAGE_CHECK(closest[8].found == 0 && closest[10].found == 0 && totals[10] == 0);
}

JAGE_TEST(abi_queries, shape_batches_match_every_native_shape_and_filter) {
    ecs::World w;
    const ecs::Entity a = box(w, 2);
    const ecs::Entity b = box(w, 4, 3);
    (void)box(w, 1, 0, true);
    ph::sync(w);
    const JageApi& api = sc::api();
    for (std::uint32_t kind = 0; kind < 3; ++kind) {
        std::array<JagePhysicsShapeQuery, 5> queries;
        queries.fill(shape(kind));
        std::array<ph::QueryFilter, 5> expected_filter{};
        queries[1].filter.flags = 15;
        expected_filter[1].triggers = true;
        queries[2].filter.layers = 1u << 3;
        expected_filter[2].layers = 1u << 3;
        queries[3].filter.ignore = a.id();
        queries[3].filter.ignore_also = b.id();
        expected_filter[3].ignore = a;
        expected_filter[3].ignore_also = b;
        queries[2].rotation_z = 0.6f;
        queries[2].rotation_w = 0.8f;
        queries[4].origin_y = 10;
        std::array<JagePhysicsQueryResult, 5> results{};
        JAGE_CHECK(api.physics_sweep_batch(sc::handle(w), queries.data(), 5, results.data(), 5) == 5);
        for (std::size_t i = 0; i < queries.size(); ++i) {
            const auto& q = queries[i];
            ph::Hit expected;
            const bool found = ph::sweep(w, query_shape(q), {q.origin_x, q.origin_y, q.origin_z}, {1, 0, 0}, 8, expected, expected_filter[i]);
            JAGE_CHECK(results[i].found == (found ? 1u : 0u));
            if (found) equal(results[i].hit, expected);
        }
        for (auto& q : queries) { q.origin_x = 2; q.size_x = q.size_y = q.size_z = 8; }
        std::array<JagePhysicsHit, 20> hits{};
        std::array<std::uint32_t, 5> totals{};
        JAGE_CHECK(api.physics_overlap_batch(sc::handle(w), queries.data(), 5, hits.data(), 20, 4, totals.data(), 5) == 5);
        for (std::size_t i = 0; i < queries.size(); ++i) {
            const auto& q = queries[i];
            const auto expected = ph::overlap(w, query_shape(q), {q.origin_x, q.origin_y, q.origin_z}, expected_filter[i]);
            JAGE_CHECK(totals[i] == expected.size());
            for (std::size_t k = 0; k < expected.size() && k < 4; ++k) equal(hits[i * 4 + k], expected[k]);
        }
    }
}

// Bug: the table refused the null world before the row saw it, so Physics.GravityOf(default) read (0, 0, 0).
JAGE_TEST(abi_queries, gravity_without_a_world_is_the_projects) {
    const JageApi& api = sc::api();
    ecs::World w;
    w.get<ph::PhysicsSettings>(w.create<ph::PhysicsSettings>())->gravity = {0, -2, 0};
    ph::set_project_gravity({1, -3.5f, 2});
    std::array<float, 3> project{}, world{};
    api.physics_gravity(nullptr, project.data());
    api.physics_gravity(sc::handle(w), world.data());
    ph::set_project_gravity(ph::PhysicsSettings{}.gravity);
    JAGE_CHECK(project == (std::array<float, 3>{1, -3.5f, 2}) && world == (std::array<float, 3>{0, -2, 0}));
}

JAGE_TEST(abi_queries, bounded_outputs_count_only_empty_and_invalid_inputs) {
    ecs::World w;
    (void)box(w, 2);
    (void)box(w, 4);
    ph::sync(w);
    JageWorld* world = sc::handle(w);
    const JageApi& api = sc::api();
    std::array<JagePhysicsRayQuery, 2> rays{ray(), ray()};
    std::array<JagePhysicsShapeQuery, 2> shapes{shape(0), shape(1)};
    for (auto& q : shapes) { q.origin_x = 3; q.size_x = q.size_y = q.size_z = 8; }
    std::array<JagePhysicsQueryResult, 3> results{};
    results[0].found = results[2].found = 99;
    JAGE_CHECK(api.physics_raycast_batch(world, rays.data(), 2, results.data() + 1, 1) == 1);
    JAGE_CHECK(results[0].found == 99 && results[2].found == 99);
    JAGE_CHECK(api.physics_sweep_batch(world, shapes.data(), 2, results.data() + 1, 1) == 1);
    JAGE_CHECK(results[0].found == 99 && results[2].found == 99);
    std::array<std::uint8_t, 3> any{99, 99, 99};
    JAGE_CHECK(api.physics_raycast_any_batch(world, rays.data(), 2, any.data() + 1, 1) == 1);
    JAGE_CHECK(any[0] == 99 && any[1] == 1 && any[2] == 99);
    std::array<JagePhysicsHit, 3> hits{};
    hits[0].stable_id = hits[2].stable_id = 99;
    std::array<std::uint32_t, 3> totals{99, 99, 99};
    JAGE_CHECK(api.physics_raycast_all_batch(world, rays.data(), 2, hits.data() + 1, 1, 1, totals.data() + 1, 2) == 1);
    JAGE_CHECK(hits[1].distance == 1.5f && totals[1] == 2);
    JAGE_CHECK(hits[0].stable_id == 99 && hits[2].stable_id == 99 && totals[0] == 99 && totals[2] == 99);
    JAGE_CHECK(api.physics_overlap_batch(world, shapes.data(), 2, hits.data() + 1, 1, 1, totals.data() + 1, 2) == 1);
    JAGE_CHECK(totals[1] == 2 && totals[2] == 99 && hits[2].stable_id == 99);
    JAGE_CHECK(api.physics_raycast_all_batch(world, rays.data(), 2, nullptr, 0, 0, totals.data(), 2) == 2 && totals[0] == 2 && totals[1] == 2);
    JAGE_CHECK(api.physics_overlap_batch(world, shapes.data(), 2, nullptr, 0, 0, totals.data(), 2) == 2 && totals[0] == 2 && totals[1] == 2);
    JAGE_CHECK(api.physics_raycast_batch(world, nullptr, 0, nullptr, 0) == 0);
    JAGE_CHECK(api.physics_raycast_any_batch(world, rays.data(), 0, nullptr, 0) == 0);
    JAGE_CHECK(api.physics_sweep_batch(nullptr, shapes.data(), 2, results.data(), 2) == 0);
    JAGE_CHECK(api.physics_raycast_all_batch(world, rays.data(), 2, nullptr, 0, 1, totals.data(), 2) == 0);
    JAGE_CHECK(api.physics_overlap_batch(world, shapes.data(), 2, hits.data(), 3, 1, nullptr, 2) == 0);
    rays[0].max_distance = -1;
    rays[1].origin_x = std::numeric_limits<float>::quiet_NaN();
    shapes[0].shape = 3;
    shapes[1].rotation_w = 0;
    JAGE_CHECK(api.physics_raycast_batch(world, rays.data(), 2, results.data(), 2) == 2 && results[0].found == 0 && results[1].found == 0);
    JAGE_CHECK(api.physics_raycast_any_batch(world, rays.data(), 2, any.data(), 2) == 2 && any[0] == 0 && any[1] == 0);
    JAGE_CHECK(api.physics_raycast_all_batch(world, rays.data(), 2, nullptr, 0, 0, totals.data(), 2) == 2 && totals[0] == 0 && totals[1] == 0);
    JAGE_CHECK(api.physics_sweep_batch(world, shapes.data(), 2, results.data(), 2) == 2 && results[0].found == 0 && results[1].found == 0);
    JAGE_CHECK(api.physics_overlap_batch(world, shapes.data(), 2, nullptr, 0, 0, totals.data(), 2) == 2 && totals[0] == 0 && totals[1] == 0);
}

// Bug: the overlap by position took layer mask 0 for no layer, and a zeroed rotation went into the query as no number.
JAGE_TEST(abi_queries, a_positional_overlap_takes_defaults_and_refuses_what_is_no_shape_as_the_batches_do) {
    ecs::World w;
    const ecs::Entity a = box(w, 2), b = box(w, 4, 3);
    ph::sync(w);
    JageWorld* world = sc::handle(w);
    const JageApi& api = sc::api();
    const float size[3] = {8, 8, 8}, upright[4] = {0, 0, 0, 1}, zero[4] = {}, center[3] = {3, 0, 0}, nowhere[3] = {std::numeric_limits<float>::quiet_NaN(), 0, 0};
    std::array<std::uint64_t, 4> out{};
    const auto count = [&](const float* rotation, const float* at, std::uint32_t layers) { return api.physics_overlap(world, 1, size, rotation, at, layers, 0, 0, out.data(), 4); };
    JAGE_CHECK(count(upright, center, 0) == 2 && out[0] == a.id() && out[1] == b.id());
    JAGE_CHECK(count(upright, center, 1u << 3) == 1 && out[0] == b.id());
    JAGE_CHECK(count(zero, center, 0) == 0 && count(upright, nowhere, 0) == 0);
    void* data = nullptr;
    JAGE_CHECK(api.physics_overlap_snapshot(world, 1, size, upright, center, 0, 0, 0, &data) == 2 && data != nullptr);
    api.memory_free(data);
    data = nullptr;
    JAGE_CHECK(api.physics_overlap_snapshot(world, 1, size, zero, center, 0, 0, 0, &data) == 0 && data == nullptr);
}

// Bug: a direction whose squared length overflows became no direction, and a rotation too small to normalise gave a shape of another size.
JAGE_TEST(abi_queries, a_direction_keeps_its_way_at_any_length_and_a_vanishing_rotation_finds_nothing) {
    ecs::World w;
    const ecs::Entity e = box(w, 4);
    ph::sync(w);
    ph::Hit unit, huge;
    JAGE_CHECK(ph::raycast(w, {}, {1, 0, 0}, 10, unit) && ph::raycast(w, {}, {1e20f, 0, 0}, 10, huge));
    JAGE_CHECK(unit.entity == e && huge.entity == e && unit.distance == huge.distance && unit.distance == 3.5f);
    const ph::QueryShape ball{ph::QueryShapeKind::Sphere, {1, 1, 1}, {}};
    JAGE_CHECK(ph::sweep(w, ball, {}, {1, 0, 0}, 10, unit) && ph::sweep(w, ball, {}, {1e20f, 0, 0}, 10, huge) && unit.distance == huge.distance);
    ph::QueryShape turned{ph::QueryShapeKind::Box, {20, 20, 20}, {1e-23f, 0, 0, 0}};
    JAGE_CHECK(ph::overlap(w, turned, {}).empty() && !ph::sweep(w, turned, {}, {1, 0, 0}, 10, unit));
    turned.rotation = {};
    JAGE_CHECK(ph::overlap(w, turned, {}).size() == 1);
}

JAGE_TEST(abi_queries, static_block_identity_and_appended_table_layout) {
    ecs::World w;
    ph::StaticRecord record;
    record.stable_id = 0x1234567812345678ULL;
    record.matrix[9] = 2;
    ph::StaticBlockDesc desc;
    desc.chunk = 3;
    desc.records = std::span(&record, 1);
    ph::PreparedBlock block;
    std::string error;
    JAGE_CHECK(ph::prepare_static_block(desc, block, error));
    JAGE_CHECK(ph::reserve_static_blocks(w, 4, 1, error));
    JAGE_CHECK(ph::commit_static_blocks(w, std::span(&block, 1), error));
    const JageApi& api = sc::api();
    const JagePhysicsRayQuery q = ray();
    JagePhysicsQueryResult result{};
    JAGE_CHECK(api.physics_raycast_batch(sc::handle(w), &q, 1, &result, 1) == 1 && result.found == 1);
    ph::Hit expected;
    JAGE_CHECK(ph::raycast(w, {0, 0, 0}, {1, 0, 0}, 8, expected));
    equal(result.hit, expected);
    JAGE_CHECK(result.hit.collider == 0 && result.hit.body == 0 && result.hit.stable_id == record.stable_id && result.hit.chunk == 3);
    static_assert(offsetof(JageApi, physics_raycast_batch) > offsetof(JageApi, capture_event));
    static_assert(offsetof(JageApi, physics_raycast_any_batch) == offsetof(JageApi, physics_raycast_batch) + sizeof(JageApi::physics_raycast_batch));
    static_assert(offsetof(JageApi, physics_raycast_all_batch) == offsetof(JageApi, physics_raycast_any_batch) + sizeof(JageApi::physics_raycast_any_batch));
    static_assert(offsetof(JageApi, physics_sweep_batch) == offsetof(JageApi, physics_raycast_all_batch) + sizeof(JageApi::physics_raycast_all_batch));
    static_assert(offsetof(JageApi, physics_overlap_batch) == offsetof(JageApi, physics_sweep_batch) + sizeof(JageApi::physics_sweep_batch));
    const auto functions = sc::abi_functions();
    const auto at = [&](std::string_view name) {
        return static_cast<std::size_t>(std::find_if(functions.begin(), functions.end(), [&](const auto& f) { return f.name == name; }) - functions.begin());
    };
    const std::size_t first = at("physics_raycast_batch");
    JAGE_CHECK(first > at("capture_event") && first + 4 < functions.size());
    JAGE_CHECK(at("physics_raycast_any_batch") == first + 1 && at("physics_raycast_all_batch") == first + 2);
    JAGE_CHECK(at("physics_sweep_batch") == first + 3 && at("physics_overlap_batch") == first + 4);
}

JAGE_TEST(abi_queries, a_query_during_a_sync_queries_nothing_and_reports_an_error) {
    constexpr std::uint64_t kMesh = 0x5e1ea5e000000906ull;
    ecs::World w;
    (void)box(w, 2);
    ph::sync(w);
    const JageApi& api = sc::api();
    JageWorld* world = sc::handle(w);
    const JagePhysicsRayQuery q = ray();
    std::uint32_t during = 99, overlapped = 99;
    void* overlap_data = &during;
    JagePhysicsQueryResult result{};
    result.found = 7;
    ph::set_mesh_binder([&](std::uint64_t id) {
        if (id != kMesh) return false;
        during = api.physics_raycast_batch(world, &q, 1, &result, 1);
        const float size[3] = {1000, 1000, 1000}, center[3] = {0, 0, 0};
        overlapped = api.physics_overlap_snapshot(world, 2, size, nullptr, center, 0xFFFFu, 0, 0, &overlap_data);
        api.physics_release(world);
        return false;
    });
    const ecs::Entity mesh = box(w, 8);
    w.get<ph::Collider>(mesh)->shape = ph::ShapeKind::Mesh;
    w.get<ph::Collider>(mesh)->mesh.id = kMesh;
    Collected got;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&collect, &got);
    ph::sync(w);
    jage::core::set_diagnostic_sink(previous, previous_user);
    ph::set_mesh_binder(nullptr);
    JAGE_CHECK(during == 0 && result.found == 7 && overlapped == 0 && overlap_data == nullptr);
    JAGE_CHECK(std::any_of(got.lines.begin(), got.lines.end(), [](const std::string& l) { return l.find("while the world's physics synced or stepped") != std::string::npos; }));
    JagePhysicsQueryResult after{};
    JAGE_CHECK(api.physics_raycast_batch(world, &q, 1, &after, 1) == 1 && after.found == 1 && after.hit.distance == 1.5f);
    ph::release(w);
}

JAGE_TEST(abi_queries, a_query_during_a_static_block_commit_or_removal_queries_nothing_and_reports_an_error) {
    ecs::World w;
    std::string error;
    ph::PreparedBlock blocks[2];
    for (std::uint32_t c = 0; c < 2; ++c) {
        ph::StaticRecord record;
        record.stable_id = 0x1234567812345600ULL + c;
        record.matrix[9] = 2 + 4 * static_cast<float>(c);
        ph::StaticBlockDesc desc;
        desc.chunk = c;
        desc.records = std::span(&record, 1);
        JAGE_CHECK(ph::prepare_static_block(desc, blocks[c], error));
    }
    JAGE_CHECK(ph::reserve_static_blocks(w, 2, 1, error));
    JAGE_CHECK(ph::commit_static_blocks(w, std::span(&blocks[0], 1), error));
    const JageApi& api = sc::api();
    JageWorld* world = sc::handle(w);
    const JagePhysicsRayQuery q = ray();
    JagePhysicsQueryResult result{};
    const auto ask = [&] { return api.physics_raycast_batch(world, &q, 1, &result, 1); };
    // a body's state, its velocity at a point and a joint's state ask as well
    const float point[3] = {};
    float values[22] = {};
    const auto ask_all = [&] {
        const std::uint32_t found = ask() + static_cast<std::uint32_t>(api.physics_state(world, 1, values) + api.physics_joint_state(world, 1, values));
        api.physics_velocity_at(world, 1, point, values);
        return found;
    };
    std::uint32_t in_commit = 99, in_removal = 99;  // 99: never asked
    ph::detail::count_jolt_allocations();
    Collected got;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&collect, &got);
    ph::detail::inside_next_jolt_allocation([&] { in_commit = ask_all(); });
    const bool committed = ph::commit_static_blocks(w, std::span(&blocks[1], 1), error);
    ph::detail::inside_next_jolt_allocation([&] { in_removal = ask_all(); });
    const std::uint32_t second = 1;
    const std::uint32_t removed = ph::remove_static_blocks(w, std::span(&second, 1));
    ph::detail::inside_next_jolt_allocation({});
    jage::core::set_diagnostic_sink(previous, previous_user);
    JAGE_CHECK(committed && removed == 1);
    JAGE_CHECK(in_commit == 0 && in_removal == 0);
    JAGE_CHECK(std::count_if(got.lines.begin(), got.lines.end(), [](const std::string& l) { return l.find("a script query ran while") != std::string::npos; }) == 8);
    JAGE_CHECK(ask() == 1 && result.found == 1 && result.hit.chunk == 0);
    ph::release(w);
}
