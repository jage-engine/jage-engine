// A ray against one body, closest points, collider triangles, and queries without allocations (manual 35, "Queries").
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <span>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/test.hpp"

namespace jage::physics::detail {
[[nodiscard]] std::uint64_t jolt_allocations() noexcept;
void count_jolt_allocations();
}  // namespace jage::physics::detail

namespace {
std::atomic<std::uint64_t> g_news{0};
}  // namespace

// The Linux thread sanitizer's runtime defines these operators too: a link error there, so that build counts Jolt only.
#if defined(__linux__) && defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define JAGE_BODY_QUERIES_NO_NEW_HOOK 1
#endif
#endif
#if !defined(JAGE_BODY_QUERIES_NO_NEW_HOOK)
void* operator new(std::size_t size) {
    g_news.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(size != 0 ? size : 1)) return p;
    std::abort();
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    g_news.fetch_add(1, std::memory_order_relaxed);
    return std::malloc(size != 0 ? size : 1);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
#endif

namespace p = jage::physics;
namespace e = jage::ecs;
namespace sc = jage::scripting;
using jage::scene::Transform;

namespace {

e::Entity box(e::World& w, p::Vec3 at, p::Vec3 size, bool dynamic = false, std::uint8_t layer = 0, bool trigger = false) {
    p::link_physics_components();
    const e::Entity x = w.create<Transform, p::Collider>();
    w.get<Transform>(x)->position = at;
    w.get<p::Collider>(x)->size = size;
    w.get<p::Collider>(x)->layer = layer;
    w.get<p::Collider>(x)->trigger = trigger;
    if (dynamic) w.add(x, e::type_id<p::RigidBody>());
    return x;
}

bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

}  // namespace

// Acceptance: a ray against one body hits that body alone, behind another, with its filter; nothing else is a body.
JAGE_TEST(body_queries, a_ray_against_one_body_hits_that_body_alone) {
    e::World w;
    const e::Entity front = box(w, {2, 0, 0}, {1, 1, 1});
    const e::Entity back = box(w, {5, 0, 0}, {1, 1, 1}, true, 3);
    const e::Entity sensor = box(w, {8, 0, 0}, {1, 1, 1}, false, 0, true);
    p::sync(w);
    p::Hit h;
    JAGE_CHECK(p::raycast_body(w, back, {0, 0, 0}, {1, 0, 0}, 20, h) && h.entity == back && h.body == back && near(h.distance, 4.5f) && near(h.normal.x, -1));
    JAGE_CHECK(p::raycast_body(w, front, {0, 0, 0}, {1, 0, 0}, 20, h) && h.entity == front && near(h.distance, 1.5f));
    JAGE_CHECK(!p::raycast_body(w, back, {0, 0, 0}, {1, 0, 0}, 4, h));
    p::QueryFilter only_zero;
    only_zero.layers = 1;
    JAGE_CHECK(!p::raycast_body(w, back, {0, 0, 0}, {1, 0, 0}, 20, h, only_zero));
    p::QueryFilter statics;
    statics.dynamics = false;
    JAGE_CHECK(!p::raycast_body(w, back, {0, 0, 0}, {1, 0, 0}, 20, h, statics));
    JAGE_CHECK(!p::raycast_body(w, sensor, {0, 0, 0}, {1, 0, 0}, 20, h));
    p::QueryFilter triggers;
    triggers.triggers = true;
    JAGE_CHECK(p::raycast_body(w, sensor, {0, 0, 0}, {1, 0, 0}, 20, h, triggers) && h.entity == sensor && near(h.distance, 7.5f));
    JAGE_CHECK(!p::raycast_body(w, e::Entity{}, {0, 0, 0}, {1, 0, 0}, 20, h));
    p::release(w);
}

// Acceptance: each collider within reach once, nearest first, with distance, point and normal; a body's own shape skips itself.
JAGE_TEST(body_queries, closest_points_name_each_collider_within_reach_with_distance_point_and_normal) {
    e::World w;
    const e::Entity near_box = box(w, {3, 0, 0}, {1, 1, 1});
    const e::Entity far_box = box(w, {0, 0, 6}, {1, 1, 1});
    const e::Entity deep = box(w, {-0.75f, 0, 0}, {1, 1, 1});
    const e::Entity ball = box(w, {0, 10, 0}, {1, 1, 1}, true);
    w.get<p::Collider>(ball)->shape = p::ShapeKind::Sphere;
    p::sync(w);
    p::QueryShape sphere;
    sphere.size = {1, 1, 1};
    p::Hit hits[4];
    const std::size_t n = p::closest_points(w, sphere, {0, 0, 0}, 3, hits);
    std::printf("    %zu hits: %.4f %.4f; %.4f %.4f\n", n, static_cast<double>(hits[0].distance), static_cast<double>(hits[0].point.x), static_cast<double>(hits[1].distance), static_cast<double>(hits[1].point.x));
    JAGE_CHECK(n == 2);
    JAGE_CHECK(hits[0].entity == deep && near(hits[0].distance, -0.25f, 1e-3f) && near(hits[0].normal.x, 1, 1e-3f));
    JAGE_CHECK(hits[1].entity == near_box && near(hits[1].distance, 2, 1e-3f) && near(hits[1].point.x, 2.5f, 1e-3f) && near(hits[1].normal.x, -1, 1e-3f));
    JAGE_CHECK(p::closest_points(w, sphere, {0, 0, 0}, 6, std::span<p::Hit>(hits, 1)) == 3 && hits[0].entity == deep);
    p::QueryFilter skip;
    skip.ignore = deep;
    JAGE_CHECK(p::closest_points(w, sphere, {0, 0, 0}, 3, hits, skip) == 1 && hits[0].entity == near_box);
    w.get<Transform>(ball)->position = {0, 0, 4};
    p::sync(w);
    const std::size_t own = p::closest_points_of(w, ball, 2, hits);
    JAGE_CHECK(own == 1 && hits[0].entity == far_box && near(hits[0].distance, 1, 1e-3f) && near(hits[0].normal.z, -1, 1e-3f));
    JAGE_CHECK(p::closest_points_of(w, e::Entity{}, 2, hits) == 0);
    p::release(w);
}

// Acceptance: a ray against one body and closest points keep their precision kilometres out, as the world's queries do.
JAGE_TEST(body_queries, a_ray_against_one_body_and_closest_points_stay_exact_kilometres_out) {
    const p::Vec3 c{8012.345f, 1.5f, -8023.456f};
    e::World w;
    const e::Entity ball = box(w, c, {1, 1, 1}, true);
    w.get<p::Collider>(ball)->shape = p::ShapeKind::Sphere;
    const e::Entity pebble = box(w, {c.x, c.y + 0.85f, c.z}, {0.2f, 0.2f, 0.2f}, true);
    w.get<p::Collider>(pebble)->shape = p::ShapeKind::Sphere;
    p::sync(w);
    const double cx = static_cast<double>(c.x), cz = static_cast<double>(c.z);
    int rays = 0;
    double ray_error = 0;
    for (int k = 0; k < 64; ++k) {
        const double a = static_cast<double>(k) * 0.09817477042468103, dx = std::cos(a), dz = std::sin(a), far = 16000;
        const p::Vec3 from{static_cast<float>(cx - dx * far - dz * 0.35), c.y, static_cast<float>(cz - dz * far + dx * 0.35)};
        const p::Vec3 dir{static_cast<float>(dx), 0, static_cast<float>(dz)};
        const double ex = static_cast<double>(dir.x), ez = static_cast<double>(dir.z), n = std::sqrt(ex * ex + ez * ez), ux = ex / n, uz = ez / n;
        const double mx = cx - static_cast<double>(from.x), mz = cz - static_cast<double>(from.z), t = mx * ux + mz * uz, q = mx * mx + mz * mz - t * t;
        p::Hit h;
        if (!p::raycast_body(w, ball, from, dir, static_cast<float>(far + 100), h) || h.entity != ball) continue;
        ++rays;
        ray_error = std::max(ray_error, std::fabs(static_cast<double>(h.distance) - (t - std::sqrt(0.25 - q))));
    }
    p::QueryShape probe;
    probe.size = {0.2f, 0.2f, 0.2f};
    p::Hit hits[4];
    const std::size_t side = p::closest_points(w, probe, {c.x + 0.65f, c.y, c.z}, 0.5f, hits);
    const float gap = side == 1 ? hits[0].distance : -1;
    const std::size_t own = p::closest_points_of(w, pebble, 0.5f, hits);
    std::printf("    16 km out at the corner: body rays %d of 64, worst %.3f mm; closest gap %.5f m (0.05), the pebble's %zu hit(s) at %.5f m (0.25)\n", rays, ray_error * 1e3,
                static_cast<double>(gap), own, static_cast<double>(own == 1 ? hits[0].distance : -1));
    JAGE_CHECK(rays == 64 && ray_error < 0.01);
    JAGE_CHECK(side == 1 && near(gap, 0.05f, 1e-3f));
    JAGE_CHECK(own == 1 && hits[0].entity == ball && near(hits[0].distance, 0.25f, 1e-3f));
    p::release(w);
}

// Acceptance: the per-frame query paths allocate nothing once warm, natively and through the ABI; cost printed for manual 35.
JAGE_TEST(body_queries, the_query_paths_allocate_nothing_once_warm) {
    p::detail::count_jolt_allocations();
    e::World w;
    for (int i = 0; i < 16; ++i)
        for (int k = 0; k < 16; ++k) (void)box(w, {static_cast<float>(i) * 1.5f, 0, static_cast<float>(k) * 1.5f}, {1, 1, 1});
    const e::Entity mover = box(w, {3, 3, 3}, {0.5f, 0.5f, 0.5f}, true);
    p::sync(w);
    const JageApi& api = sc::api();
    JagePhysicsRayQuery ray{};
    ray.origin_x = 3; ray.origin_y = 5; ray.origin_z = 3.2f; ray.direction_y = -1; ray.max_distance = 20;
    JagePhysicsShapeQuery shape{};
    shape.size_x = shape.size_y = shape.size_z = 2.5f;
    shape.rotation_w = 1;
    shape.origin_x = 6; shape.origin_z = 6; shape.max_distance = 1;
    JagePhysicsHit hits[16];
    std::uint32_t totals[1];
    JagePhysicsQueryResult result{};
    p::Hit native[16];
    const std::uint64_t mover_id = mover.id();
    p::QueryShape sphere;
    sphere.size = {1, 1, 1};
    struct Kind { const char* name; void (*run)(void*); };
    struct Ctx { e::World* w; const JageApi* api; JagePhysicsRayQuery* ray; JagePhysicsShapeQuery* shape; JagePhysicsHit* hits; std::uint32_t* totals; JagePhysicsQueryResult* result; p::Hit* native; std::uint64_t mover; p::QueryShape* sphere; std::uint32_t found; float* vertices; };
    float vertex_buffer[36 * 3];
    Ctx c{&w, &api, &ray, &shape, hits, totals, &result, native, mover_id, &sphere, 0, vertex_buffer};
    const Kind kinds[] = {
        {"closest ray", [](void* x) { Ctx& c = *static_cast<Ctx*>(x); p::Hit h; c.found += p::raycast(*c.w, {3, 5, 3.2f}, {0, -1, 0}, 20, h) ? 1 : 0; }},
        {"sphere sweep", [](void* x) { Ctx& c = *static_cast<Ctx*>(x); p::Hit h; c.found += p::sweep(*c.w, *c.sphere, {3, 5, 3.2f}, {0, -1, 0}, 20, h) ? 1 : 0; }},
        {"all-hit ray, ABI", [](void* x) { Ctx& c = *static_cast<Ctx*>(x); c.found += c.api->physics_raycast_all_batch(sc::handle(*c.w), c.ray, 1, c.hits, 16, 16, c.totals, 1); }},
        {"box overlap, ABI", [](void* x) { Ctx& c = *static_cast<Ctx*>(x); c.found += c.api->physics_overlap_batch(sc::handle(*c.w), c.shape, 1, c.hits, 16, 16, c.totals, 1); }},
        {"closest points, ABI", [](void* x) { Ctx& c = *static_cast<Ctx*>(x); c.found += c.api->physics_closest_points_batch(sc::handle(*c.w), c.shape, 1, c.hits, 16, 16, c.totals, 1); }},
        {"body closest points, ABI", [](void* x) { Ctx& c = *static_cast<Ctx*>(x); c.found += c.api->physics_closest_points_body(sc::handle(*c.w), c.mover, 3, nullptr, c.hits, 16); }},
        {"body ray, ABI", [](void* x) { Ctx& c = *static_cast<Ctx*>(x); c.found += c.api->physics_raycast_body_batch(sc::handle(*c.w), &c.mover, c.ray, 1, c.result, 1); }},
        {"body triangles, ABI", [](void* x) { Ctx& c = *static_cast<Ctx*>(x); c.found += c.api->physics_shape_triangles(sc::handle(*c.w), c.mover, c.vertices, 36) == 36 ? 1 : 0; }},
    };
    constexpr int kRounds = 2000;
    bool none = true;
    for (const Kind& k : kinds) {
        k.run(&c);
        const std::uint64_t news = g_news.load(), jolt = p::detail::jolt_allocations();
        const std::int64_t t0 = jage::platform::monotonic_ns();
        for (int i = 0; i < kRounds; ++i) k.run(&c);
        const double ns = static_cast<double>(jage::platform::monotonic_ns() - t0) / kRounds;
        const std::uint64_t new_allocs = g_news.load() - news, jolt_allocs = p::detail::jolt_allocations() - jolt;
        std::printf("    %s: %.0f ns, %.2f allocations a query (%llu new, %llu Jolt)\n", k.name, ns, static_cast<double>(new_allocs + jolt_allocs) / kRounds, static_cast<unsigned long long>(new_allocs),
                    static_cast<unsigned long long>(jolt_allocs));
        none = none && new_allocs == 0 && jolt_allocs == 0;
    }
    JAGE_CHECK(c.found > 0);
    JAGE_CHECK(none);
    p::release(w);
}

// Acceptance: the appended ABI rows answer as the C++ API, follow physics_overlap_batch and query nothing during a sync.
JAGE_TEST(body_queries, the_abi_rows_equal_the_cpp_api_follow_the_query_rows_and_refuse_during_a_sync) {
    e::World w;
    const e::Entity target = box(w, {4, 0, 0}, {1, 1, 1}, true);
    w.get<p::RigidBody>(target)->gravity_scale = 0;
    (void)box(w, {0, 0, 3}, {1, 1, 1});
    p::sync(w);
    const JageApi& api = sc::api();
    JageWorld* world = sc::handle(w);
    JagePhysicsRayQuery ray{};
    ray.direction_x = 1;
    ray.max_distance = 10;
    const std::uint64_t id = target.id();
    JagePhysicsQueryResult result{};
    p::Hit expected;
    JAGE_CHECK(api.physics_raycast_body_batch(world, &id, &ray, 1, &result, 1) == 1 && result.found == 1);
    JAGE_CHECK(p::raycast_body(w, target, {0, 0, 0}, {1, 0, 0}, 10, expected) && result.hit.collider == expected.entity.id() && result.hit.distance == expected.distance);
    JagePhysicsShapeQuery shape{};
    shape.size_x = shape.size_y = shape.size_z = 1;
    shape.rotation_w = 1;
    shape.max_distance = 4;
    JagePhysicsHit hits[4];
    std::uint32_t total = 0;
    p::QueryShape sphere;
    sphere.size = {1, 1, 1};
    p::Hit native[4];
    const std::size_t n = p::closest_points(w, sphere, {0, 0, 0}, 4, native);
    JAGE_CHECK(n == 2 && api.physics_closest_points_batch(world, &shape, 1, hits, 4, 4, &total, 1) == 1 && total == 2);
    for (std::size_t k = 0; k < n; ++k) JAGE_CHECK(hits[k].collider == native[k].entity.id() && hits[k].distance == native[k].distance && hits[k].point_x == native[k].point.x && hits[k].normal_z == native[k].normal.z);
    JAGE_CHECK(api.physics_closest_points_batch(world, &shape, 1, nullptr, 0, 0, &total, 1) == 1 && total == 2);
    for (JagePhysicsHit& h : hits) h = JagePhysicsHit{};
    JAGE_CHECK(api.physics_closest_points_body(world, id, 4, nullptr, hits, 4) == p::closest_points_of(w, target, 4, native));
    JAGE_CHECK(hits[0].collider == native[0].entity.id() && hits[0].distance == native[0].distance && hits[0].point_x == native[0].point.x && hits[0].normal_z == native[0].normal.z);
    std::vector<p::Vec3> triangles;
    JAGE_CHECK(p::shape_triangles(w, target, triangles) && triangles.size() == 36);
    float vertices[36 * 3];
    JAGE_CHECK(api.physics_shape_triangles(world, id, vertices, 36) == 36 && vertices[3] == triangles[1].x && vertices[107] == triangles[35].z);
    JAGE_CHECK(api.physics_shape_triangles(world, id, nullptr, 0) == 36);
    static_assert(offsetof(JageApi, physics_raycast_body_batch) > offsetof(JageApi, physics_overlap_batch));
    static_assert(offsetof(JageApi, physics_closest_points_batch) == offsetof(JageApi, physics_raycast_body_batch) + sizeof(JageApi::physics_raycast_body_batch));
    static_assert(offsetof(JageApi, physics_closest_points_body) == offsetof(JageApi, physics_closest_points_batch) + sizeof(JageApi::physics_closest_points_batch));
    static_assert(offsetof(JageApi, physics_shape_triangles) == offsetof(JageApi, physics_closest_points_body) + sizeof(JageApi::physics_closest_points_body));
    std::uint32_t during = 99;
    constexpr std::uint64_t kMesh = 0x5e1ea5e000000929ull;
    p::set_mesh_binder([&](std::uint64_t asset) {
        if (asset == kMesh) during = api.physics_closest_points_body(world, id, 4, nullptr, hits, 4) + api.physics_shape_triangles(world, id, vertices, 36) + api.physics_raycast_body_batch(world, &id, &ray, 1, &result, 1) +
                                      api.physics_closest_points_batch(world, &shape, 1, hits, 4, 4, &total, 1);
        return false;
    });
    const e::Entity mesh = box(w, {9, 0, 0}, {1, 1, 1});
    w.get<p::Collider>(mesh)->shape = p::ShapeKind::Mesh;
    w.get<p::Collider>(mesh)->mesh.id = kMesh;
    p::sync(w);
    p::set_mesh_binder(nullptr);
    JAGE_CHECK(during == 0);
    p::release(w);
}
