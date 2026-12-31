// Physics (manual 35): the dependency, bodies, forces, determinism, contact events and shapes; one test per acceptance line.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/third_party.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/held_import.hpp"
#include "jage/test/models.hpp"
#include "jage/test/timing.hpp"
#include "jage/test/test.hpp"

namespace p = jage::physics;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace jage::physics::detail {
[[nodiscard]] bool type_info_complete() noexcept;
bool jolt_assert_failed(const char* expression, const char* message, const char* file, unsigned int line);
[[nodiscard]] bool jolt_asserts_routed();
[[nodiscard]] std::uint32_t body_id_of(ecs::World& world, ecs::Entity entity);
bool save_body_shape_with_children(ecs::World& world, ecs::Entity entity, std::vector<std::uint8_t>& out);
void limit_body_ids(ecs::World& world, std::uint32_t limit);
}  // namespace jage::physics::detail

namespace {

e::Entity box(e::World& w, p::Vec3 at, p::Vec3 size, bool dynamic, float mass = 0) {
    p::link_physics_components();
    const e::Entity x = w.create<Transform, p::Collider>();
    w.get<Transform>(x)->position = at;
    w.get<p::Collider>(x)->size = size;
    if (dynamic) {
        w.add(x, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(x)->mass = mass;
    }
    return x;
}

void no_gravity(e::World& w) {
    const e::Entity s = w.create<p::PhysicsSettings>();
    w.get<p::PhysicsSettings>(s)->gravity = {0, 0, 0};
}

void undamped(e::World& w, e::Entity b) {
    w.get<p::RigidBody>(b)->linear_damping = 0;
    w.get<p::RigidBody>(b)->angular_damping = 0;
}

bool near(float a, float b, float eps) { return std::fabs(a - b) <= eps; }

void steps(e::World& w, int n, float dt = 1.0f / 60) { for (int i = 0; i < n; ++i) p::step(w, dt); }

}  // namespace

// Acceptance (D26 section 4): Jolt is pinned, its MIT notice ships in every build, single precision and cross-platform deterministic.
JAGE_TEST(jolt, the_dependency_is_pinned_and_ships_its_notice) {
    const auto names = jage::core::third_party_names();
    JAGE_CHECK(std::find(names.begin(), names.end(), std::string_view("Jolt Physics")) != names.end());
    JAGE_CHECK(jage::core::third_party_notices().find("Jolt Physics 5.6.0") != std::string_view::npos);
    JAGE_CHECK(p::backend_version() == "Jolt 5.6.0");
}

// Acceptance: Jolt and physics build with RTTI where the engine does, so what physics derives from Jolt's classes or hands to a std::function
// has the type info a sanitized caller's vptr check reads (macos-ubsan failed on it without).
JAGE_TEST(jolt, the_classes_derived_from_jolts_carry_type_info) {
#if defined(__cpp_rtti) || defined(__GXX_RTTI) || defined(_CPPRTTI)
    JAGE_CHECK(p::detail::type_info_complete());
#endif
}

// A Jolt assert is an Error of physics naming its expression, message, file and line; a build with Jolt's asserts routes them there.
JAGE_TEST(jolt, an_assert_of_jolt_is_an_error_naming_its_expression_and_place) {
    JAGE_CHECK(p::detail::jolt_asserts_routed());
    jage::core::ThreadErrorScope errors;
    JAGE_CHECK(p::detail::jolt_assert_failed("inValue < 2", "a message", "Jolt/Physics/Body.cpp", 42));
    JAGE_CHECK(p::detail::jolt_assert_failed("inOther", nullptr, "Jolt/Core/Array.h", 7));
    JAGE_CHECK(errors.errors() == 2 && errors.first_subsystem() == "physics" && errors.first_error() == "Jolt assert failed: inValue < 2: a message at Jolt/Physics/Body.cpp:42");
}

// Acceptance: a dynamic body falls onto a static collider and rests on it; the body goes with its entity.
JAGE_TEST(bodies, a_box_falls_onto_the_floor_rests_and_goes_with_its_entity) {
    e::World w;
    (void)box(w, {0, -0.5f, 0}, {20, 1, 20}, false);
    const e::Entity crate = box(w, {0, 3, 0}, {1, 1, 1}, true, 10);
    const e::Entity faller = box(w, {50, 100, 0}, {1, 1, 1}, true, 1);
    w.get<p::RigidBody>(faller)->linear_damping = 0;
    steps(w, 30);
    // free fall: half a second from rest under 9.81 m/s2 (Jolt's damping is off, integration semi-implicit)
    JAGE_CHECK(near(w.get_read<Transform>(faller)->position.y, 100 - 0.5f * 9.81f * 0.25f, 0.05f));
    steps(w, 150);
    JAGE_CHECK(near(w.get_read<Transform>(crate)->position.y, 0.5f, 0.025f));  // Jolt's penetration slop is 2 cm
    JAGE_CHECK(w.get_read<p::RigidBody>(crate)->sleeping);
    JAGE_CHECK(p::stats(w).bodies == 3);
    w.destroy(crate);
    p::step(w, 1.0f / 60);
    JAGE_CHECK(p::stats(w).bodies == 2 && p::stats(w).dynamic == 1);
    p::release(w);
}

// Bug: a body under a turned parent took its scale from its world matrix, whose rounding changed as it rolled, so its shape rebuilt and woke it every step:
// a ball dropped on a floor 0.119 degrees off level rolled on without end. A parent out of an imported matrix is uniform but for its last bits.
JAGE_TEST(bodies, a_ball_under_a_turned_parent_dropped_on_a_box_or_a_mesh_floor_rests_where_it_lands_and_sleeps) {
    const float tilt = 0.0010357928f;
    struct Case { const char* name; bool mesh; p::Vec3 scale; };
    for (const Case& c : {Case{"a box floor", false, {1, 1, 1}}, Case{"a mesh floor", true, {1, 1, 1}}, Case{"a mesh floor, a parent out of a matrix", true, {1, 1.0000001f, 0.99999994f}}}) {
        e::World w;
        const e::Entity floor = box(w, {0, c.mesh ? 0.0f : -0.1f, 0}, {20, 0.2f, 20}, false);
        w.get<Transform>(floor)->rotation = {tilt, 0, 0, std::sqrt(1 - tilt * tilt)};
        if (c.mesh) {
            w.get<p::Collider>(floor)->shape = p::ShapeKind::Mesh;
            p::ShapeData md;
            for (int z = 0; z <= 10; ++z)
                for (int x = 0; x <= 10; ++x) md.points.push_back({-10.0f + 2.0f * static_cast<float>(x), 0, -10.0f + 2.0f * static_cast<float>(z)});
            for (std::uint32_t z = 0; z < 10; ++z)
                for (std::uint32_t x = 0; x < 10; ++x) {
                    const std::uint32_t i = z * 11 + x;
                    md.indices.insert(md.indices.end(), {i, i + 11, i + 1, i + 1, i + 11, i + 12});
                }
            p::set_shape_data(w, floor, md);
        }
        const e::Entity holder = w.create<Transform>();
        w.get<Transform>(holder)->position = {1.3f, 0.6f, -0.7f};
        w.get<Transform>(holder)->rotation = {0, 0.9748f, 0, -0.2231f};
        w.get<Transform>(holder)->scale = c.scale;
        const e::Entity ball = box(w, {0, 0, 0}, {0.24f, 0.24f, 0.24f}, true, 10);
        w.get<p::Collider>(ball)->shape = p::ShapeKind::Sphere;
        w.get<p::RigidBody>(ball)->linear_damping = 0;
        JAGE_CHECK(e::set_parent(w, ball, holder));
        w.get<Transform>(ball)->position = {0.4f, 0.9f, 0.3f};
        const auto where = [&] {
            const auto m = jage::scene::world_matrix(w, ball);
            return p::Vec3{m.at(0, 3), m.at(1, 3), m.at(2, 3)};
        };
        steps(w, 60);
        const p::Vec3 landed = where();
        steps(w, 540);
        const p::Vec3 rest = where();
        const float moved = std::hypot(rest.x - landed.x, rest.z - landed.z);
        const bool asleep = w.get_read<p::RigidBody>(ball)->sleeping;
        std::printf("    %s: the ball moved %.4f m in the 9 s after it landed, asleep %d\n", c.name, static_cast<double>(moved), asleep ? 1 : 0);
        JAGE_CHECK(near(landed.y, 0.12f, 0.025f) && moved < 0.02f && asleep);
        p::release(w);
    }
}

// Bug: the collider query honoured the Enabled component alone, so an entity disabled with the ECS enable bit (set_enabled, a scene's hidden subtree) kept its body, its
// contacts and its query hits while the CSG combines and every other system treated it as gone.
JAGE_TEST(bodies, a_disabled_entity_takes_part_in_no_body_contact_or_query) {
    e::World w;
    p::Hit hit;
    // a disabled floor: no body, no hit, no contact, and the crate falls through where it stood
    const e::Entity floor = box(w, {0, -0.5f, 0}, {20, 1, 20}, false);
    const e::Entity crate = box(w, {0, 1, 0}, {1, 1, 1}, true, 1);
    w.set_enabled(floor, false);
    steps(w, 90);
    JAGE_CHECK(!p::body_state(w, floor).exists && p::stats(w).bodies == 1 && p::take_events(w).empty());
    JAGE_CHECK(!p::raycast(w, {5, 50, 5}, {0, -1, 0}, 100, hit) && w.get_read<Transform>(crate)->position.y < -5);
    // enabled again: the body is back, a ray hits it and the crate lands on it
    w.set_enabled(floor, true);
    w.get<Transform>(crate)->position = {0, 2, 0};
    w.get<p::RigidBody>(crate)->linear_velocity = {0, 0, 0};
    steps(w, 150);
    JAGE_CHECK(p::body_state(w, floor).exists && p::raycast(w, {5, 50, 5}, {0, -1, 0}, 100, hit) && hit.entity == floor);
    JAGE_CHECK(near(w.get_read<Transform>(crate)->position.y, 0.5f, 0.025f) && p::stats(w).contacts == 1);
    // a disabled collider below a body leaves the other one; a disabled body takes both
    const e::Entity raft = w.create<Transform, p::RigidBody>();
    w.get<Transform>(raft)->position = {30, 10, 0};
    w.get<p::RigidBody>(raft)->allow_sleep = false;
    const e::Entity left = box(w, {-1, 0, 0}, {1, 1, 1}, false), right = box(w, {1, 0, 0}, {1, 1, 1}, false);
    JAGE_CHECK(e::set_parent(w, left, raft) && e::set_parent(w, right, raft));
    w.set_enabled(right, false);
    const e::Entity settings = w.create<p::PhysicsSettings>();
    w.get<p::PhysicsSettings>(settings)->gravity = {0, 0, 0};
    steps(w, 2);
    JAGE_CHECK(p::raycast(w, {29, 20, 0}, {0, -1, 0}, 100, hit) && hit.entity == left);
    JAGE_CHECK(!p::raycast(w, {31, 20, 0}, {0, -1, 0}, 100, hit));
    w.set_enabled(right, true);
    w.set_enabled(raft, false);
    steps(w, 2);
    JAGE_CHECK(!p::body_state(w, raft).exists && !p::raycast(w, {29, 20, 0}, {0, -1, 0}, 100, hit) && !p::raycast(w, {31, 20, 0}, {0, -1, 0}, 100, hit));
    // a disabled settings entity is no settings entity: gravity is the default again
    const e::Entity ball = box(w, {60, 100, 0}, {1, 1, 1}, true, 1);
    w.get<p::RigidBody>(ball)->allow_sleep = false;
    steps(w, 30);
    JAGE_CHECK(near(w.get_read<Transform>(ball)->position.y, 100, 0.01f));
    w.set_enabled(settings, false);
    steps(w, 30);
    JAGE_CHECK(w.get_read<Transform>(ball)->position.y < 99);
    p::release(w);
}

// `has_collider` says yes for exactly the enabled bodies a step makes a shape of; a disabled one keeps its Collider.
JAGE_TEST(bodies, a_body_has_a_collider_where_a_step_gives_it_a_shape) {
    e::World w;
    p::link_physics_components();
    no_gravity(w);
    const auto make = [&] { return w.create<Transform, p::RigidBody>(); };
    const e::Entity bare = make(), own = box(w, {0, 0, 0}, {1, 1, 1}, true), parent = make(), holder = make(), hider = make();
    const e::Entity between = w.create<Transform>(), part = box(w, {10, 0, 0}, {1, 1, 1}, false);
    const e::Entity rider = box(w, {20, 0, 0}, {1, 1, 1}, true), hidden = box(w, {30, 0, 0}, {1, 1, 1}, false);
    JAGE_CHECK(e::set_parent(w, between, parent) && e::set_parent(w, part, between) && e::set_parent(w, rider, holder) && e::set_parent(w, hidden, hider));
    w.set_enabled(hidden, false);
    steps(w, 1);
    struct Case { const char* name; e::Entity body; bool shape; };
    for (const Case& c : {Case{"no collider", bare, false}, Case{"its own", own, true}, Case{"a grandchild's", parent, true}, Case{"one of a child that is a body", holder, false},
                          Case{"that child", rider, true}, Case{"a disabled child's", hider, false}}) {
        if (p::has_collider(w, c.body) != c.shape || p::body_state(w, c.body).exists != c.shape) std::printf("    %s\n", c.name);
        JAGE_CHECK(p::has_collider(w, c.body) == c.shape && p::body_state(w, c.body).exists == c.shape);
    }
    for (const e::Entity x : {own, bare}) w.set_enabled(x, false);
    steps(w, 1);
    JAGE_CHECK(p::has_collider(w, own) && !p::body_state(w, own).exists && !p::has_collider(w, bare));
    w.destroy(own);
    JAGE_CHECK(!p::has_collider(w, own));
    p::release(w);
}

// Bug: Jolt wakes nothing when a body leaves the world, so a crate asleep on a floor that was then disabled, or on a leaf that left a static compound, hung in the air.
JAGE_TEST(bodies, a_crate_asleep_on_a_body_that_is_disabled_or_loses_a_leaf_falls) {
    e::World w;
    const e::Entity floor = box(w, {0, -0.5f, 0}, {20, 1, 20}, false);
    const e::Entity crate = box(w, {0, 0.6f, 0}, {1, 1, 1}, true, 1);
    steps(w, 240);
    JAGE_CHECK(w.get_read<p::RigidBody>(crate)->sleeping && near(w.get_read<Transform>(crate)->position.y, 0.5f, 0.025f));
    w.set_enabled(floor, false);
    steps(w, 60);
    JAGE_CHECK(!w.get_read<p::RigidBody>(crate)->sleeping && w.get_read<Transform>(crate)->position.y < -1);
    // a static compound of two leaves with a crate asleep on the right one: the leaf is disabled and the shape rebuilt
    const e::Entity raft = w.create<Transform, p::RigidBody>();
    w.get<Transform>(raft)->position = {40, -0.5f, 0};
    w.get<p::RigidBody>(raft)->motion = p::MotionType::Static;
    const e::Entity left = box(w, {-1, 0, 0}, {1, 1, 1}, false), right = box(w, {1, 0, 0}, {1, 1, 1}, false);
    JAGE_CHECK(e::set_parent(w, left, raft) && e::set_parent(w, right, raft));
    const e::Entity second = box(w, {41, 0.6f, 0}, {1, 1, 1}, true, 1);
    steps(w, 240);
    JAGE_CHECK(w.get_read<p::RigidBody>(second)->sleeping && near(w.get_read<Transform>(second)->position.y, 0.5f, 0.025f));
    w.set_enabled(right, false);
    steps(w, 60);
    JAGE_CHECK(!w.get_read<p::RigidBody>(second)->sleeping && w.get_read<Transform>(second)->position.y < -1);
    p::release(w);
}

// Acceptance: a destroyed world takes its physics with it, so a world built at its address starts empty and raises no exits for it.
JAGE_TEST(bodies, a_world_built_at_a_destroyed_worlds_address_starts_without_its_physics) {
    alignas(e::World) unsigned char storage[sizeof(e::World)];
    e::World* first = new (storage) e::World;
    (void)box(*first, {0, -0.5f, 0}, {20, 1, 20}, false);
    (void)box(*first, {0, 1, 0}, {1, 1, 1}, true, 1);
    steps(*first, 60);
    JAGE_CHECK(p::stats(*first).bodies == 2 && p::stats(*first).steps == 60 && p::stats(*first).contacts == 1);
    first->~World();
    e::World* second = new (storage) e::World;
    JAGE_CHECK(p::stats(*second).bodies == 0 && p::stats(*second).steps == 0 && p::stats(*second).contacts == 0);
    JAGE_CHECK(p::take_events(*second).empty());
    (void)box(*second, {0, 0, 0}, {1, 1, 1}, false);
    steps(*second, 2);
    JAGE_CHECK(p::stats(*second).bodies == 1 && p::stats(*second).steps == 2 && p::take_events(*second).empty());
    second->~World();
}

// Acceptance: a kinematic body follows its Transform and pushes dynamic ones; a parented dynamic body writes its local Transform.
JAGE_TEST(bodies, kinematic_bodies_push_and_parented_bodies_write_local_transforms) {
    e::World w;
    (void)box(w, {0, -0.5f, 0}, {20, 1, 20}, false);
    const e::Entity crate = box(w, {0, 0.5f, 0}, {1, 1, 1}, true, 10);
    const e::Entity pusher = box(w, {-2, 0.5f, 0}, {1, 1, 1}, true);
    w.get<p::RigidBody>(pusher)->motion = p::MotionType::Kinematic;
    for (int i = 0; i < 60; ++i) {
        w.get<Transform>(pusher)->position.x += 0.05f;
        p::step(w, 1.0f / 60);
    }
    JAGE_CHECK(w.get_read<Transform>(crate)->position.x > 0.4f);
    const e::Entity parent = w.create<Transform>();
    w.get<Transform>(parent)->position = {100, 0, 0};
    const e::Entity child = box(w, {0, 10, 0}, {1, 1, 1}, true, 1);
    JAGE_CHECK(e::set_parent(w, child, parent));
    steps(w, 10);
    const Transform& t = *w.get_read<Transform>(child);
    JAGE_CHECK(near(t.position.x, 0, 1e-3f) && t.position.y < 10 && t.position.y > 9);
    JAGE_CHECK(near(p::body_state(w, child).position.x, 100, 1e-3f));
    p::release(w);
}

// Acceptance (D16 section 7, CCD): a body at 240 m/s that is Continuous stops at a 10 cm wall, a Discrete one is on the other side.
JAGE_TEST(bodies, a_continuous_body_stops_at_a_thin_wall_a_discrete_one_passes) {
    e::World w;
    no_gravity(w);
    (void)box(w, {5, 0, 10}, {0.1f, 10, 60}, false);
    e::Entity bodies[2];
    for (int i = 0; i < 2; ++i) {
        bodies[i] = box(w, {0.5f, 0, i == 0 ? 0.0f : 20.0f}, {0.2f, 0.2f, 0.2f}, true, 1);
        w.get<p::Collider>(bodies[i])->shape = p::ShapeKind::Sphere;
        w.get<p::RigidBody>(bodies[i])->linear_velocity = {240, 0, 0};
        w.get<p::RigidBody>(bodies[i])->quality = i == 0 ? p::MotionQuality::Discrete : p::MotionQuality::Continuous;
        undamped(w, bodies[i]);
    }
    steps(w, 4);
    const float discrete = w.get_read<Transform>(bodies[0])->position.x, continuous = w.get_read<Transform>(bodies[1])->position.x;
    std::printf("x after 4 steps at 240 m/s: discrete %.3f continuous %.3f\n", static_cast<double>(discrete), static_cast<double>(continuous));
    JAGE_CHECK(discrete > 5.5f);
    JAGE_CHECK(continuous < 4.95f);
    p::release(w);
}

// Acceptance: a game's write to the Transform teleports the body, a write to the velocity sets it.
JAGE_TEST(bodies, a_game_write_to_transform_or_velocity_applies_before_the_next_step) {
    e::World w;
    no_gravity(w);
    const e::Entity b = box(w, {0, 0, 0}, {1, 1, 1}, true, 1);
    undamped(w, b);
    p::sync(w);
    w.get<p::RigidBody>(b)->linear_velocity = {3, 0, 0};
    steps(w, 60);
    JAGE_CHECK(near(w.get_read<Transform>(b)->position.x, 3, 1e-3f));
    w.get<Transform>(b)->position = {10, 0, 0};
    p::step(w, 1.0f / 60);
    JAGE_CHECK(near(w.get_read<Transform>(b)->position.x, 10.05f, 1e-3f));
    p::release(w);
}

JAGE_TEST(bodies, invalid_poses_skip_rewind_and_leave_the_world_on_sync) {
    e::World w;
    const auto b = box(w, {3, 0, 0}, {1, 1, 1}, false);
    p::sync(w);
    w.get<Transform>(b)->position.x = std::numeric_limits<float>::infinity();
    p::pose_bodies(w, {&b, 1});
    JAGE_CHECK(p::body_state(w, b).position.x == 3);
    std::size_t errors = 0;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity == jage::core::Severity::Error && d.message.find("invalid physics transform") != std::string_view::npos) ++*static_cast<std::size_t*>(u);
    }, &errors);
    p::sync(w);
    p::sync(w);
    JAGE_CHECK(!p::body_state(w, b).exists && errors == 1);
    w.get<Transform>(b)->position.x = 7;
    p::sync(w);
    JAGE_CHECK(p::body_state(w, b).position.x == 7);
    w.get<Transform>(b)->rotation.w = 0;
    p::sync(w);
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(!p::body_state(w, b).exists && errors == 2);
}

JAGE_TEST(bodies, an_invalid_parent_or_leaf_excludes_the_whole_compound) {
    e::World w;
    const auto parent = w.create<Transform>();
    const auto b = box(w, {}, {1, 1, 1}, true);
    const auto leaf = box(w, {2, 0, 0}, {1, 1, 1}, false);
    JAGE_CHECK(e::set_parent(w, b, parent) && e::set_parent(w, leaf, b));
    w.get<Transform>(parent)->position.z = -std::numeric_limits<float>::infinity();
    p::sync(w);
    JAGE_CHECK(!p::body_state(w, b).exists);
    w.get<Transform>(parent)->position.z = 1;
    p::sync(w);
    JAGE_CHECK(p::body_state(w, b).exists);
    w.get<Transform>(leaf)->scale.y = std::numeric_limits<float>::quiet_NaN();
    p::sync(w);
    JAGE_CHECK(!p::body_state(w, b).exists);
    w.get<Transform>(leaf)->scale.y = 1;
    p::sync(w);
    JAGE_CHECK(p::body_state(w, b).exists);
    w.get<Transform>(leaf)->scale.x = 2;
    w.get<p::Collider>(leaf)->center.x = std::numeric_limits<float>::max();
    p::sync(w);
    JAGE_CHECK(!p::body_state(w, b).exists);
}

JAGE_TEST(bodies, affine_static_and_dynamic_shear_rules) {
    // non-streamed static entity carrying a sheared AffineTransform builds exact sheared box hull
    {
        e::World w;
        const e::Entity st = w.create<Transform, jage::scene::AffineTransform, p::Collider>();
        auto& at = *w.get<jage::scene::AffineTransform>(st);
        const double m[12] = {1, 0, 0, 1.5, 1, 0, 0, 0, 1, 4, 0.5, 0};
        for (int i = 0; i < 12; ++i) at.matrix[i] = m[i];
        w.get<p::Collider>(st)->shape = p::ShapeKind::Box;
        w.get<p::Collider>(st)->size = {1, 1, 1};
        p::sync(w);
        p::Hit h;
        JAGE_CHECK(p::raycast(w, {5.0f, 4.0f, 0.0f}, {0, -1, 0}, 10.0f, h) && h.entity == st && near(h.point.y, 1.0f, 2e-3f));
        p::release(w);
    }
    // dynamic body carrying a sheared AffineTransform is refused with an error and not added
    {
        std::size_t errors = 0;
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Error && d.message.find("sheared AffineTransform") != std::string_view::npos) ++(*static_cast<std::size_t*>(u));
        }, &errors);
        e::World w;
        const e::Entity dyn = w.create<Transform, jage::scene::AffineTransform, p::RigidBody, p::Collider>();
        auto& at = *w.get<jage::scene::AffineTransform>(dyn);
        const double m[12] = {1, 0, 0, 1.5, 1, 0, 0, 0, 1, 0, 2, 0};
        for (int i = 0; i < 12; ++i) at.matrix[i] = m[i];
        w.get<p::RigidBody>(dyn)->motion = p::MotionType::Dynamic;
        w.get<p::Collider>(dyn)->size = {1, 1, 1};
        p::sync(w);
        jage::test::install_sink();
        p::Hit h;
        JAGE_CHECK(errors == 1 && !p::raycast(w, {0, 5, 0}, {0, -1, 0}, 10.0f, h));
        p::release(w);
    }
    // dynamic body with TRS-only shear (no AffineTransform) keeps decompose_rt shape with 0 errors
    {
        std::size_t errors = 0;
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Error) ++(*static_cast<std::size_t*>(u));
        }, &errors);
        e::World w;
        no_gravity(w);
        const e::Entity parent = w.create<Transform>();
        w.get<Transform>(parent)->scale = {2, 1, 1};
        const e::Entity child = w.create<Transform, p::RigidBody, p::Collider>();
        (void)e::set_parent(w, child, parent);
        const float s45 = std::sin(0.78539816f * 0.5f), c45 = std::cos(0.78539816f * 0.5f);
        w.get<Transform>(child)->rotation = {0, 0, s45, c45};
        w.get<p::RigidBody>(child)->motion = p::MotionType::Dynamic;
        w.get<p::Collider>(child)->size = {1, 1, 1};
        p::sync(w);
        jage::test::install_sink();
        p::Hit h;
        std::vector<std::uint8_t> shape_bytes;
        JAGE_CHECK(errors == 0 && p::raycast(w, {0, 5, 0}, {0, -1, 0}, 10.0f, h) && h.entity == child);
        JAGE_CHECK(jage::physics::detail::save_body_shape_with_children(w, child, shape_bytes) && shape_bytes.size() == 45 &&
                   jage::core::sha256(shape_bytes).hex() == "cf9e91286da960254d2c62c534e7d6fe946b2d658152dc28309c9879b8bead8b");
        p::release(w);
    }
    // sheared static Mesh collider honours lazy set_mesh_binder (unbound mesh asset id)
    {
        constexpr std::uint64_t kLazyMesh = 0x51fa196500000101ull;
        const std::vector<p::Vec3> verts = {{-1, 0, -1}, {1, 0, -1}, {1, 0, 1}, {-1, 0, 1}, {0, 1, 0}};
        const std::vector<std::uint32_t> tris = {0, 2, 1, 0, 3, 2, 0, 1, 4, 1, 2, 4, 2, 3, 4, 3, 0, 4};
        std::size_t binder_calls = 0, errors = 0;
        p::set_mesh_binder([&](std::uint64_t id) {
            if (id != kLazyMesh) return false;
            ++binder_calls;
            p::bind_mesh(id, verts, tris);
            return true;
        });
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Error) ++(*static_cast<std::size_t*>(u));
        }, &errors);
        e::World w;
        const e::Entity st = w.create<Transform, jage::scene::AffineTransform, p::Collider>();
        auto& at = *w.get<jage::scene::AffineTransform>(st);
        const double m[12] = {1, 0, 0, 2.0, 1, 0, 0, 0, 1, 0, 0, 0};
        for (int i = 0; i < 12; ++i) at.matrix[i] = m[i];
        w.get<p::Collider>(st)->shape = p::ShapeKind::Mesh;
        w.get<p::Collider>(st)->mesh.id = kLazyMesh;
        p::sync(w);
        jage::test::install_sink();
        p::set_mesh_binder({});
        p::Hit h;
        // apex (0,1,0) shears to (2,1,0); ray down at x=1.8 hits sheared slope above y=0.5
        JAGE_CHECK(errors == 0 && binder_calls == 1 && p::raycast(w, {1.8f, 4.0f, 0.0f}, {0, -1, 0}, 10.0f, h) && h.entity == st && h.point.y > 0.5f);
        p::release(w);
    }
    // sheared static Mesh collider honours set_shape_data even with mesh.id == 0
    {
        const std::vector<p::Vec3> verts = {{-1, 0, -1}, {1, 0, -1}, {1, 0, 1}, {-1, 0, 1}, {0, 1, 0}};
        const std::vector<std::uint32_t> tris = {0, 2, 1, 0, 3, 2, 0, 1, 4, 1, 2, 4, 2, 3, 4, 3, 0, 4};
        std::size_t errors = 0;
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Error) ++(*static_cast<std::size_t*>(u));
        }, &errors);
        e::World w;
        const e::Entity st = w.create<Transform, jage::scene::AffineTransform, p::Collider>();
        auto& at = *w.get<jage::scene::AffineTransform>(st);
        const double m[12] = {1, 0, 0, 2.0, 1, 0, 0, 0, 1, 0, 0, 0};
        for (int i = 0; i < 12; ++i) at.matrix[i] = m[i];
        w.get<p::Collider>(st)->shape = p::ShapeKind::Mesh;
        p::set_shape_data(w, st, p::ShapeData{verts, tris, {}, 0, 1});
        p::sync(w);
        jage::test::install_sink();
        p::Hit h;
        JAGE_CHECK(errors == 0 && p::raycast(w, {1.8f, 4.0f, 0.0f}, {0, -1, 0}, 10.0f, h) && h.entity == st && h.point.y > 0.5f);
        p::release(w);
    }
}

// Acceptance: forces, impulses, accelerations and velocity changes at the centre and at points, and torques, follow Newton.
JAGE_TEST(forces, impulses_and_forces_at_points_follow_newton) {
    e::World w;
    no_gravity(w);
    const e::Entity b = box(w, {0, 0, 0}, {1, 1, 1}, true, 2);
    undamped(w, b);
    p::sync(w);
    p::add_force(w, b, {4, 0, 0}, p::ForceMode::Impulse);
    p::step(w, 1.0f / 60);
    JAGE_CHECK(near(w.get_read<p::RigidBody>(b)->linear_velocity.x, 2, 1e-5f));
    p::add_force(w, b, {1, 0, 0}, p::ForceMode::VelocityChange);
    p::step(w, 1.0f / 60);
    JAGE_CHECK(near(w.get_read<p::RigidBody>(b)->linear_velocity.x, 3, 1e-5f));
    p::add_force(w, b, {0, 6, 0}, p::ForceMode::Acceleration);
    p::step(w, 1.0f / 60);
    JAGE_CHECK(near(w.get_read<p::RigidBody>(b)->linear_velocity.y, 0.1f, 1e-5f));
    p::add_force(w, b, {0, 0, 120}, p::ForceMode::Force);
    p::step(w, 1.0f / 60);
    JAGE_CHECK(near(w.get_read<p::RigidBody>(b)->linear_velocity.z, 1, 1e-5f));
    p::add_torque(w, b, {0, 1, 0}, p::ForceMode::VelocityChange);
    p::step(w, 1.0f / 60);
    JAGE_CHECK(near(w.get_read<p::RigidBody>(b)->angular_velocity.y, 1, 1e-4f));
    // an impulse off the centre also spins: L = r x J about the centre of mass, J / m along
    const e::Entity c = box(w, {10, 0, 0}, {1, 1, 1}, true, 2);
    undamped(w, c);
    p::sync(w);
    p::add_force_at(w, c, {0, 0, 2}, {10.5f, 0, 0}, p::ForceMode::Impulse);
    p::step(w, 1.0f / 60);
    const p::BodyState s = p::body_state(w, c);
    JAGE_CHECK(near(s.linear_velocity.z, 1, 1e-5f));
    JAGE_CHECK(near(s.angular_velocity.y, -1.0f / s.inertia.y, 1e-4f));
    JAGE_CHECK(near(p::velocity_at(w, c, {10.5f, 0, 0}).z, s.linear_velocity.z - s.angular_velocity.y * 0.5f, 1e-4f));
    p::release(w);
}

// Acceptance (the river-map game's sea): the boat's motion is identical across two runs with the same input, and across worker counts; the hash is
// pinned, so CI holds Linux x86-64 and Windows to the macOS arm64 result.
JAGE_TEST(determinism, the_boat_moves_identically_across_runs_and_worker_counts) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(1);
    const p::SceneReport single = p::run_scene(240);
    jage::jobs::stop();
    jage::jobs::start(4);
    const p::SceneReport a = p::run_scene(240), b = p::run_scene(240);
    std::printf("physics scene hash %016llx boat %.3f %.3f %.3f roll %.2f pitch %.2f hits %u exits %u triggers %u dock %d crates %d character %d at %.3f %.3f %.3f\n",
                static_cast<unsigned long long>(a.hash), static_cast<double>(a.boat.x), static_cast<double>(a.boat.y), static_cast<double>(a.boat.z),
                static_cast<double>(a.max_roll), static_cast<double>(a.max_pitch), a.collisions, a.exits, a.triggers, static_cast<int>(a.boat_hit_dock),
                static_cast<int>(a.crates_resting), static_cast<int>(a.character_grounded), static_cast<double>(a.character.x), static_cast<double>(a.character.y),
                static_cast<double>(a.character.z));
    JAGE_CHECK(a.hash == b.hash);
    JAGE_CHECK(a.hash == single.hash);
    JAGE_CHECK(a.hash == 0xcc373b06bd5ce585ull);
    JAGE_CHECK(a.boat_hit_dock && a.triggers >= 1 && a.crates_resting && a.character_grounded);
    JAGE_CHECK(a.max_roll < 10 && a.max_pitch < 10);
}

// Acceptance (the river-map game's sea): a step on the job system gives the state the inline step gives: a pile of 64 boxes, a pile that crosses the default
// threshold, and the boat scene with every step on the job system hash alike on four workers and on one.
JAGE_TEST(determinism, a_step_on_the_job_system_hashes_like_the_inline_step) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(4);
    const p::PileReport inline_pile = p::run_pile(64, 120, 0xFFFFFFFFu), job_pile = p::run_pile(64, 120, 1);
    std::printf("pile of 64: inline hash %016llx job hash %016llx, %llu job steps, %llu jobs queued\n", static_cast<unsigned long long>(inline_pile.hash), static_cast<unsigned long long>(job_pile.hash),
                static_cast<unsigned long long>(job_pile.job_steps), static_cast<unsigned long long>(job_pile.jobs_queued));
    JAGE_CHECK(inline_pile.job_steps == 0 && inline_pile.jobs_queued == 0);
    JAGE_CHECK(job_pile.job_steps == 120 && job_pile.jobs_queued > 0);
    JAGE_CHECK(inline_pile.hash == job_pile.hash);
    // 600 active bodies are past the default threshold of 512: the step chooses the job system by itself
    const p::PileReport big_inline = p::run_pile(600, 40, 0xFFFFFFFFu), big_default = p::run_pile(600, 40, 0);
    JAGE_CHECK(big_inline.job_steps == 0 && big_default.job_steps == 40 && big_default.jobs_queued > 0);
    JAGE_CHECK(big_inline.hash == big_default.hash);
    const p::SceneReport boat = p::run_scene(240, 30, 1);
    JAGE_CHECK(boat.job_steps == 240 && boat.hash == 0xcc373b06bd5ce585ull);
    jage::jobs::stop();
    jage::jobs::start(1);
    const p::PileReport single = p::run_pile(64, 120, 1);
    JAGE_CHECK(single.job_steps == 120 && single.jobs_queued == 0 && single.hash == inline_pile.hash);
    jage::jobs::stop();
}

// Acceptance: contacts and triggers raise one enter and one exit per collider pair, in a fixed order, with the normal from a to b.
JAGE_TEST(events, contacts_and_triggers_enter_and_exit_once) {
    e::World w;
    const e::Entity floor = box(w, {0, -0.5f, 0}, {20, 1, 20}, false);
    const e::Entity crate = box(w, {0, 1, 0}, {1, 1, 1}, true, 1);
    steps(w, 60);
    // Jolt drops the contacts of a body that falls asleep: the crate must be asleep here, or the pair is never put to the test
    JAGE_CHECK(w.get_read<p::RigidBody>(crate)->sleeping);
    std::vector<p::ContactEvent> ev = p::take_events(w);
    JAGE_CHECK(ev.size() == 1 && ev[0].kind == p::ContactEvent::Kind::CollisionEnter);
    steps(w, 30);
    JAGE_CHECK(w.get_read<p::RigidBody>(crate)->sleeping && p::take_events(w).empty() && p::stats(w).contacts == 1);
    JAGE_CHECK(ev[0].a.id() == std::min(floor.id(), crate.id()) && ev[0].b.id() == std::max(floor.id(), crate.id()));
    JAGE_CHECK(ev[0].normal.y > 0.9f && ev[0].speed > 1);
    w.get<Transform>(crate)->position = {0, 5, 0};
    steps(w, 2);
    ev = p::take_events(w);
    JAGE_CHECK(ev.size() == 1 && ev[0].kind == p::ContactEvent::Kind::CollisionExit);
    const e::Entity gate = box(w, {10, 2, 0}, {4, 1, 4}, false);
    w.get<p::Collider>(gate)->trigger = true;
    const e::Entity ball = box(w, {10, 4, 0}, {0.5f, 0.5f, 0.5f}, true, 1);
    w.get<p::Collider>(ball)->shape = p::ShapeKind::Sphere;
    steps(w, 60);
    ev = p::take_events(w);
    std::size_t enters = 0, exits = 0, hits = 0;
    for (const p::ContactEvent& x : ev) {
        if (x.kind == p::ContactEvent::Kind::TriggerEnter && x.a == gate && x.b == ball) ++enters;
        if (x.kind == p::ContactEvent::Kind::TriggerExit && x.a == gate && x.b == ball) ++exits;
        if (x.kind == p::ContactEvent::Kind::CollisionEnter && (x.a == gate || x.b == gate)) ++hits;
    }
    JAGE_CHECK(enters == 1 && exits == 1 && hits == 0);
    JAGE_CHECK(w.get_read<Transform>(ball)->position.y < 0.5f);
    p::release(w);
}

// A compound body with a trigger leaf disables manifold reduction so solid and trigger contacts stay separate across steps and rebuilds.
JAGE_TEST(events, rolling_dynamic_body_with_trigger_leaf_stays_entered_over_static_box) {
    // 1) Rolling dynamic sphere (r 0.25 m) with larger child trigger sphere (r 0.5 m) over one static box:
    // stays supported at y=0.25 while overlapping and exits only after rolling off the box.
    {
        e::World w;
        const e::Entity floor = box(w, {10, -0.5f, 0}, {20, 1, 3}, false);
        const e::Entity ball = w.create<Transform, p::RigidBody, p::Collider>();
        w.get<Transform>(ball)->position = {1, 0.25f, 0};
        p::RigidBody& rb = *w.get<p::RigidBody>(ball);
        rb.linear_velocity = {8, 0, 0};
        rb.angular_velocity = {0, 0, -8.0f / 0.25f};
        rb.linear_damping = rb.angular_damping = 0;
        rb.allow_sleep = false;
        p::Collider& c = *w.get<p::Collider>(ball);
        c.shape = p::ShapeKind::Sphere;
        c.size = {0.5f, 0.5f, 0.5f};
        const e::Entity trig = w.create<Transform, p::Collider>();
        w.get<Transform>(trig)->position = {0, 0, 0};
        p::Collider& tc = *w.get<p::Collider>(trig);
        tc.shape = p::ShapeKind::Sphere;
        tc.size = {1.0f, 1.0f, 1.0f};
        tc.trigger = true;
        JAGE_CHECK(e::set_parent(w, trig, ball));

        int enters = 0, exits_on_box = 0, exits_off_box = 0;
        float exit_x = 0.0f;
        for (int i = 0; i < 180; ++i) {
            p::step(w, 1.0f / 60.0f);
            const p::Vec3 pos = w.get_read<Transform>(ball)->position;
            if (pos.x <= 19.5f) JAGE_CHECK(near(pos.y, 0.25f, 0.02f));
            for (const p::ContactEvent& ev : p::take_events(w)) {
                if (ev.a != trig || ev.b != floor) continue;
                if (ev.kind == p::ContactEvent::Kind::TriggerEnter) ++enters;
                if (ev.kind == p::ContactEvent::Kind::TriggerExit) {
                    if (pos.x <= 20.0f) ++exits_on_box;
                    else { ++exits_off_box; exit_x = pos.x; }
                }
            }
        }
        std::printf("    rolling dynamic + trigger leaf: enters=%d exits_on_box=%d exits_off_box=%d exit_x=%.3f\n",
                    enters, exits_on_box, exits_off_box, static_cast<double>(exit_x));
        JAGE_CHECK(enters == 1 && exits_on_box == 0 && exits_off_box == 1 && exit_x > 20.0f);
        p::release(w);
    }

    // 2) Runtime rebuild: attaching a trigger leaf to an already-rolling solid dynamic body invalidates its contact cache.
    {
        e::World w;
        const e::Entity floor = box(w, {20, -0.5f, 0}, {40, 1, 3}, false);
        const e::Entity ball = w.create<Transform, p::RigidBody, p::Collider>();
        w.get<Transform>(ball)->position = {1, 0.25f, 0};
        p::RigidBody& rb = *w.get<p::RigidBody>(ball);
        rb.linear_velocity = {8, 0, 0};
        rb.angular_velocity = {0, 0, -8.0f / 0.25f};
        rb.linear_damping = rb.angular_damping = 0;
        rb.allow_sleep = false;
        p::Collider& c = *w.get<p::Collider>(ball);
        c.shape = p::ShapeKind::Sphere;
        c.size = {0.5f, 0.5f, 0.5f};
        steps(w, 10);
        (void)p::take_events(w);
        const e::Entity trig = w.create<Transform, p::Collider>();
        w.get<Transform>(trig)->position = {0, 0, 0};
        p::Collider& tc = *w.get<p::Collider>(trig);
        tc.shape = p::ShapeKind::Sphere;
        tc.size = {1.0f, 1.0f, 1.0f};
        tc.trigger = true;
        JAGE_CHECK(e::set_parent(w, trig, ball));
        int enters = 0, exits = 0;
        for (int i = 0; i < 90; ++i) {
            p::step(w, 1.0f / 60.0f);
            JAGE_CHECK(near(w.get_read<Transform>(ball)->position.y, 0.25f, 0.02f));
            for (const p::ContactEvent& ev : p::take_events(w)) {
                if (ev.a == trig && ev.b == floor && ev.kind == p::ContactEvent::Kind::TriggerEnter) ++enters;
                if (ev.a == trig && ev.b == floor && ev.kind == p::ContactEvent::Kind::TriggerExit) ++exits;
            }
        }
        std::printf("    runtime rebuild + trigger leaf: enters=%d exits=%d y=%.3f\n",
                    enters, exits, static_cast<double>(w.get_read<Transform>(ball)->position.y));
        JAGE_CHECK(enters == 1 && exits == 0);
        p::release(w);
    }

    // 3) Two trigger leaves on one dynamic body both fire TriggerEnter over a static box.
    {
        e::World w;
        no_gravity(w);
        const e::Entity floor = box(w, {10, -0.5f, 0}, {20, 1, 3}, false);
        const e::Entity body = w.create<Transform, p::RigidBody, p::Collider>();
        w.get<Transform>(body)->position = {5, 0.25f, 0};
        w.get<p::RigidBody>(body)->linear_velocity = {4, 0, 0};
        w.get<p::RigidBody>(body)->allow_sleep = false;
        p::Collider& c1 = *w.get<p::Collider>(body);
        c1.shape = p::ShapeKind::Sphere;
        c1.size = {1.0f, 1.0f, 1.0f};
        c1.trigger = true;
        const e::Entity child = w.create<Transform, p::Collider>();
        w.get<Transform>(child)->position = {0, 0, 0};
        p::Collider& c2 = *w.get<p::Collider>(child);
        c2.shape = p::ShapeKind::Sphere;
        c2.size = {0.8f, 0.8f, 0.8f};
        c2.trigger = true;
        JAGE_CHECK(e::set_parent(w, child, body));
        int e1 = 0, e2 = 0, x1 = 0, x2 = 0;
        for (int i = 0; i < 60; ++i) {
            p::step(w, 1.0f / 60.0f);
            for (const p::ContactEvent& ev : p::take_events(w)) {
                if (ev.a == body && ev.b == floor && ev.kind == p::ContactEvent::Kind::TriggerEnter) ++e1;
                if (ev.a == body && ev.b == floor && ev.kind == p::ContactEvent::Kind::TriggerExit) ++x1;
                if (ev.a == child && ev.b == floor && ev.kind == p::ContactEvent::Kind::TriggerEnter) ++e2;
                if (ev.a == child && ev.b == floor && ev.kind == p::ContactEvent::Kind::TriggerExit) ++x2;
            }
        }
        std::printf("    two trigger leaves on one body: e1=%d e2=%d x1=%d x2=%d\n", e1, e2, x1, x2);
        JAGE_CHECK(e1 == 1 && e2 == 1 && x1 == 0 && x2 == 0);
        p::release(w);
    }

    // 4) Toggling trigger on an overlapping collider ends the old collision pair and starts a trigger pair.
    {
        e::World w;
        no_gravity(w);
        const e::Entity floor = box(w, {10, -0.5f, 0}, {20, 1, 3}, false);
        const e::Entity ball = w.create<Transform, p::RigidBody, p::Collider>();
        w.get<Transform>(ball)->position = {5, 0.20f, 0};
        w.get<p::RigidBody>(ball)->allow_sleep = false;
        p::Collider& c = *w.get<p::Collider>(ball);
        c.shape = p::ShapeKind::Sphere;
        c.size = {0.5f, 0.5f, 0.5f};
        steps(w, 5);
        (void)p::take_events(w);
        w.get<p::Collider>(ball)->trigger = true;
        int col_exits = 0, trig_enters = 0, trig_exits = 0;
        for (int i = 0; i < 5; ++i) {
            p::step(w, 1.0f / 60.0f);
            for (const p::ContactEvent& ev : p::take_events(w)) {
                if (ev.kind == p::ContactEvent::Kind::CollisionExit && ((ev.a == ball && ev.b == floor) || (ev.a == floor && ev.b == ball))) ++col_exits;
                if (ev.kind == p::ContactEvent::Kind::TriggerEnter && ev.a == ball && ev.b == floor) ++trig_enters;
                if (ev.kind == p::ContactEvent::Kind::TriggerExit && ev.a == ball && ev.b == floor) ++trig_exits;
            }
        }
        w.get<Transform>(ball)->position = {5, 5.0f, 0};
        for (int i = 0; i < 5; ++i) {
            p::step(w, 1.0f / 60.0f);
            for (const p::ContactEvent& ev : p::take_events(w)) {
                if (ev.kind == p::ContactEvent::Kind::TriggerExit && ev.a == ball && ev.b == floor) ++trig_exits;
            }
        }
        std::printf("    trigger toggle on overlapping body: col_exits=%d trig_enters=%d trig_exits=%d\n", col_exits, trig_enters, trig_exits);
        JAGE_CHECK(col_exits == 1 && trig_enters == 1 && trig_exits == 1);
        p::release(w);
    }
}

namespace {
// a static valley of two triangles meeting along the z axis, each sloping up to x = -2 or x = 2 at height 1.5, `half` long in z
e::Entity valley(e::World& w, float half) {
    const e::Entity v = box(w, {0, 0, 0}, {1, 1, 1}, false);
    w.get<p::Collider>(v)->shape = p::ShapeKind::Mesh;
    p::ShapeData d;
    d.points = {{0, 0, -half}, {0, 0, half}, {-2, 1.5f, 0}, {2, 1.5f, 0}};
    d.indices = {1, 0, 2, 0, 1, 3};
    p::set_shape_data(w, v, d);
    return v;
}
// a weightless sphere of radius 0.25 in the valley, 1 cm into both slopes
e::Entity valley_ball(e::World& w, float z) {
    const e::Entity b = w.create<Transform, p::RigidBody, p::Collider>();
    w.get<Transform>(b)->position = {0, 0.3f, z};
    w.get<p::RigidBody>(b)->allow_sleep = false;
    w.get<p::Collider>(b)->shape = p::ShapeKind::Sphere;
    w.get<p::Collider>(b)->size = {0.5f, 0.5f, 0.5f};
    return b;
}
struct KindCounts { int enter = 0, exit = 0, trigger_enter = 0, trigger_exit = 0, other = 0, steps_with_events = 0; };
KindCounts count_kinds(e::World& w, e::Entity ball, e::Entity floor, int n) {
    KindCounts k;
    for (int i = 0; i < n; ++i) {
        p::step(w, 1.0f / 60);
        const std::vector<p::ContactEvent> ev = p::take_events(w);
        if (!ev.empty()) ++k.steps_with_events;
        for (const p::ContactEvent& x : ev) {
            const bool solid = x.a.id() == std::min(ball.id(), floor.id()) && x.b.id() == std::max(ball.id(), floor.id());
            const bool trig = x.a == ball && x.b == floor;
            if (x.kind == p::ContactEvent::Kind::CollisionEnter && solid) ++k.enter;
            else if (x.kind == p::ContactEvent::Kind::CollisionExit && solid) ++k.exit;
            else if (x.kind == p::ContactEvent::Kind::TriggerEnter && trig) ++k.trigger_enter;
            else if (x.kind == p::ContactEvent::Kind::TriggerExit && trig) ++k.trigger_exit;
            else ++k.other;
        }
    }
    return k;
}
}  // namespace

// Bug: a body touching two triangles of one mesh kept its pair's kind when its trigger flag flipped, the sub-pair count going 2, 1, 2 with no exit or enter.
JAGE_TEST(events, a_trigger_flip_on_a_body_touching_two_triangles_exits_the_old_kind_and_enters_the_new) {
    e::World w;
    no_gravity(w);
    const e::Entity floor = valley(w, 2);
    const e::Entity ball = valley_ball(w, 0);
    const KindCounts start = count_kinds(w, ball, floor, 5);
    w.get<p::Collider>(ball)->trigger = true;
    const KindCounts to_trigger = count_kinds(w, ball, floor, 5);
    w.get<p::Collider>(ball)->trigger = false;
    const KindCounts to_solid = count_kinds(w, ball, floor, 5);
    w.get<Transform>(ball)->position = {0, 5, 0};
    const KindCounts away = count_kinds(w, ball, floor, 5);
    std::printf("    start enter=%d; to trigger exit=%d trigger_enter=%d; to solid trigger_exit=%d enter=%d; away exit=%d trigger_exit=%d; other=%d\n", start.enter, to_trigger.exit,
                to_trigger.trigger_enter, to_solid.trigger_exit, to_solid.enter, away.exit, away.trigger_exit, start.other + to_trigger.other + to_solid.other + away.other);
    JAGE_CHECK(start.enter == 1 && start.exit == 0 && start.other == 0);
    JAGE_CHECK(to_trigger.exit == 1 && to_trigger.trigger_enter == 1 && to_trigger.enter == 0 && to_trigger.trigger_exit == 0 && to_trigger.other == 0 && to_trigger.steps_with_events == 1);
    JAGE_CHECK(to_solid.trigger_exit == 1 && to_solid.enter == 1 && to_solid.exit == 0 && to_solid.trigger_enter == 0 && to_solid.other == 0 && to_solid.steps_with_events == 1);
    JAGE_CHECK(away.exit == 1 && away.trigger_exit == 0 && away.enter == 0 && away.other == 0);
    p::release(w);
}

namespace {
// eight trigger spheres sliding along the valley turn solid at once: each pair's enter comes from a persisted contact the rebuild forwards, at 1/30 s two per sub-pair
std::vector<std::uint8_t> flip_events(unsigned workers, int& enters) {
    p::link_physics_components();
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(workers);
    std::vector<std::uint8_t> bytes;
    enters = 0;
    {
        e::World w;
        const e::Entity s = w.create<p::PhysicsSettings>();
        w.get<p::PhysicsSettings>(s)->gravity = {0, 0, 0};
        w.get<p::PhysicsSettings>(s)->parallel_bodies = 1;
        (void)valley(w, 20);
        std::vector<e::Entity> balls;
        for (int i = 0; i < 8; ++i) {
            balls.push_back(valley_ball(w, -6 + 1.5f * static_cast<float>(i)));
            w.get<p::RigidBody>(balls.back())->linear_velocity = {0, 0, 1 + 0.25f * static_cast<float>(i)};
            w.get<p::Collider>(balls.back())->trigger = true;
        }
        auto record = [&](int n) {
            for (int i = 0; i < n; ++i) {
                p::step(w, 1.0f / 30);
                for (const p::ContactEvent& x : p::take_events(w)) {
                    if (x.kind == p::ContactEvent::Kind::CollisionEnter) ++enters;
                    const std::uint8_t kind = static_cast<std::uint8_t>(x.kind);
                    const std::uint64_t ids[2] = {x.a.id(), x.b.id()};
                    const float values[7] = {x.point.x, x.point.y, x.point.z, x.normal.x, x.normal.y, x.normal.z, x.speed};
                    bytes.push_back(kind);
                    bytes.insert(bytes.end(), reinterpret_cast<const std::uint8_t*>(ids), reinterpret_cast<const std::uint8_t*>(ids) + sizeof ids);
                    bytes.insert(bytes.end(), reinterpret_cast<const std::uint8_t*>(values), reinterpret_cast<const std::uint8_t*>(values) + sizeof values);
                }
            }
        };
        record(3);
        for (const e::Entity b : balls) w.get<p::Collider>(b)->trigger = false;
        record(3);
        p::release(w);
    }
    jage::jobs::stop();
    return bytes;
}
}  // namespace

// Acceptance: enters taken from persisted contacts a rebuild forwards over two collision steps keep the first step's point, so the events are the same bits on 1, 2, 4 and 8 workers.
JAGE_TEST(determinism, a_trigger_flip_forwarding_persisted_contacts_at_two_collision_steps_raises_the_same_events_on_any_worker_count) {
    int enters_one = 0;
    const std::vector<std::uint8_t> one = flip_events(1, enters_one);
    std::printf("    1 worker: %zu bytes, %d enters, hash %016llx\n", one.size(), enters_one, static_cast<unsigned long long>(jage::core::xxh64(one.data(), one.size(), 0)));
    JAGE_CHECK(enters_one == 8);
    for (const unsigned workers : {2u, 4u, 8u}) {
        int enters = 0;
        const std::vector<std::uint8_t> got = flip_events(workers, enters);
        std::printf("    %u workers: %zu bytes, %d enters, hash %016llx\n", workers, got.size(), enters, static_cast<unsigned long long>(jage::core::xxh64(got.data(), got.size(), 0)));
        JAGE_CHECK(enters == 8 && got == one);
    }
}

// Acceptance: a body filters as one, so colliders of one body on other layers or masks are refused with a reason and equal ones build.
JAGE_TEST(shapes, the_colliders_of_one_body_share_a_layer_and_a_mask) {
    e::World w;
    jage::core::ThreadErrorScope errors;
    auto raft = [&](std::uint8_t layer, std::uint16_t mask, float x) {
        const e::Entity body = w.create<Transform, p::RigidBody>();
        w.get<Transform>(body)->position = {x, 10, 0};
        for (int i = 0; i < 2; ++i) {
            const e::Entity part = box(w, {static_cast<float>(i) * 2 - 1, 0, 0}, {1, 1, 1}, false);
            if (i == 1) { w.get<p::Collider>(part)->layer = layer; w.get<p::Collider>(part)->collides_with = mask; }
            JAGE_CHECK(e::set_parent(w, part, body));
        }
        return body;
    };
    const e::Entity same = raft(0, p::kAllLayers, 0), other_layer = raft(5, p::kAllLayers, 10), other_mask = raft(0, 0x00FF, 20);
    p::sync(w);
    JAGE_CHECK(p::stats(w).bodies == 1 && p::body_state(w, same).exists && !p::body_state(w, other_layer).exists && !p::body_state(w, other_mask).exists);
    JAGE_CHECK(errors.errors() == 2 && errors.first_error().find("share one layer and mask") != std::string_view::npos);
    p::release(w);
}

// Acceptance: box, sphere, capsule, cylinder, convex, mesh, heightfield, compound and CSG shapes collide where their geometry is.
JAGE_TEST(shapes, every_shape_kind_collides_where_its_geometry_is) {
    e::World w;
    p::Hit h;
    auto top = [&](float x, float z) { return p::raycast(w, {x, 50, z}, {0, -1, 0}, 100, h) ? 50 - h.distance : -1000.0f; };
    const e::Entity sphere = box(w, {0, 0, 0}, {2, 2, 2}, false);
    w.get<p::Collider>(sphere)->shape = p::ShapeKind::Sphere;
    const e::Entity capsule = box(w, {5, 0, 0}, {1, 4, 1}, false);
    w.get<p::Collider>(capsule)->shape = p::ShapeKind::Capsule;
    const e::Entity cylinder = box(w, {10, 0, 0}, {2, 3, 2}, false);
    w.get<p::Collider>(cylinder)->shape = p::ShapeKind::Cylinder;
    const e::Entity hull = box(w, {15, 0, 0}, {1, 1, 1}, false);
    w.get<p::Collider>(hull)->shape = p::ShapeKind::Convex;
    p::ShapeData hd;
    hd.points = {{-1, 0, -1}, {1, 0, -1}, {-1, 0, 1}, {1, 0, 1}, {0, 2, 0}};
    p::set_shape_data(w, hull, hd);
    const e::Entity mesh = box(w, {20, 0, 0}, {1, 1, 1}, false);
    w.get<p::Collider>(mesh)->shape = p::ShapeKind::Mesh;
    p::ShapeData md;
    md.points = {{-1, 1, -1}, {1, 1, -1}, {-1, 1, 1}, {1, 1, 1}};
    md.indices = {0, 2, 1, 1, 2, 3};
    p::set_shape_data(w, mesh, md);
    const e::Entity field = box(w, {30, 0, 0}, {1, 1, 1}, false);
    w.get<p::Collider>(field)->shape = p::ShapeKind::Heightfield;
    p::ShapeData fd;
    fd.samples = 8;
    fd.spacing = 1;
    for (int z = 0; z < 8; ++z) for (int x = 0; x < 8; ++x) fd.heights.push_back(static_cast<float>(x) * 0.5f);
    p::set_shape_data(w, field, fd);
    const e::Entity scaled = box(w, {40, 0, 0}, {1, 1, 1}, false);
    w.get<Transform>(scaled)->scale = {2, 2, 2};
    p::sync(w);
    JAGE_CHECK(near(top(0, 0), 1, 1e-3f));
    JAGE_CHECK(near(top(5, 0), 2, 1e-3f));
    JAGE_CHECK(near(top(10, 0), 1.5f, 1e-3f));
    JAGE_CHECK(near(top(15, 0), 2, 1e-2f) && near(top(15.5f, 0), 1, 2e-2f));
    JAGE_CHECK(near(top(20, 0), 1, 1e-3f) && top(21.5f, 0) < 0);
    JAGE_CHECK(near(top(30 - 3.5f + 2, 0.2f), 1, 1e-2f) && near(top(30 - 3.5f + 6, 0.2f), 3, 1e-2f));
    JAGE_CHECK(near(top(40, 0), 1, 1e-3f));
    // a compound: a body whose children carry colliders weighs their density times their volume
    const e::Entity raft = w.create<Transform, p::RigidBody>();
    w.get<Transform>(raft)->position = {0, 30, 30};
    for (int i = 0; i < 2; ++i) {
        const e::Entity part = box(w, {static_cast<float>(i) * 2 - 1, 0, 0}, {1, 1, 1}, false);
        JAGE_CHECK(e::set_parent(w, part, raft));
    }
    p::sync(w);
    JAGE_CHECK(near(p::body_state(w, raft).mass, 2000, 1));
    JAGE_CHECK(p::body_of(w, e::Entity::from_id(e::children_of(w, raft)[0].id)) == raft);
    // a CsgBody's collider: a ray through the carved hole passes, one beside it hits the slab's top
    jage::csg::link_csg_components();
    const e::Entity slab = w.create<Transform, jage::csg::CsgBody, p::Collider>();
    w.get<Transform>(slab)->position = {60, 0, 0};
    w.get<jage::csg::CsgBody>(slab)->source = {jage::csg::CsgShapeKind::Box, {4, 1, 4}, 24, {}};
    w.get<p::Collider>(slab)->shape = p::ShapeKind::Csg;
    (void)jage::csg::carve(w, slab, jage::csg::CsgOp::Subtract, {jage::csg::CsgShapeKind::Box, {1, 2, 1}, 24, {}}, jage::csg::Mat4d::identity());
    jage::csg::update(w, true);
    p::sync(w);
    JAGE_CHECK(top(60, 0) < -10 && near(top(61.5f, 0), 0.5f, 1e-3f));
    jage::csg::release(w);
    p::release(w);
}

namespace {
// Warning and Error lines, each with its subsystem, while the sink is installed.
struct Collected { std::mutex mutex; std::vector<std::string> lines; };
void collect(const jage::core::Diagnostic& d, void* user) {
    if (d.severity < jage::core::Severity::Warning) return;
    Collected& c = *static_cast<Collected*>(user);
    const std::lock_guard<std::mutex> lock(c.mutex);
    c.lines.push_back(std::string(d.subsystem) + ": " + std::string(d.message));
}
// A combine of one box brush (2 m unless `size`) with an exact Csg collider on the combine.
e::Entity greybox(e::World& w, p::Vec3 at, p::Vec3 brush_at, p::Vec3 size = {2, 2, 2}) {
    const e::Entity c = w.create<Transform, jage::csg::CsgCombine, p::Collider>();
    w.get<Transform>(c)->position = at;
    w.get<jage::csg::CsgCombine>(c)->collider = jage::csg::CsgCollider::Exact;
    w.get<p::Collider>(c)->shape = p::ShapeKind::Csg;
    const e::Entity b = w.create<Transform, jage::csg::CsgBrush>();
    w.get<Transform>(b)->position = brush_at;
    w.get<jage::csg::CsgBrush>(b)->size = size;
    JAGE_CHECK(e::set_parent(w, b, c));
    return c;
}
bool has_line(const Collected& c, std::string_view text) { return std::any_of(c.lines.begin(), c.lines.end(), [&](const std::string& l) { return l.find(text) != std::string::npos; }); }
}  // namespace

// A collider's offset, size and rotation are in its entity's space: under a non-uniform scale, turned along x, and on a child of a moved parent
JAGE_TEST(shapes, a_colliders_offset_size_and_rotation_follow_its_entitys_scale_and_parents) {
    e::World w;
    p::Hit h;
    auto near_to = [](float a, float b) { return std::fabs(a - b) < 2e-3f; };
    // a box of 1 x 2 x 0.5 centred at (0.5, 1, 0.25) on an entity at (10, 0, 0) scaled (2, 1, 3): x 10 to 12, y 0 to 2, z 0 to 1.5
    const e::Entity plate = box(w, {10, 0, 0}, {1, 2, 0.5f}, false);
    w.get<Transform>(plate)->scale = {2, 1, 3};
    w.get<p::Collider>(plate)->center = {0.5f, 1, 0.25f};
    // a capsule 2 m long and 0.5 m across, turned a quarter about z so it lies along x, centred at (0, 0.5, 1) of an entity at (-10, 0, 0)
    const e::Entity rod = box(w, {-10, 0, 0}, {0.5f, 2, 0.5f}, false);
    w.get<p::Collider>(rod)->shape = p::ShapeKind::Capsule;
    w.get<p::Collider>(rod)->rotation = {0, 0, 0.70710678f, 0.70710678f};
    w.get<p::Collider>(rod)->center = {0, 0.5f, 1};
    // the plate's box on a child at (1, 0, 0) of a parent at (0, 0, -20): x 1 to 3, y 0 to 2, z -20 to -18.5
    const e::Entity rack = w.create<Transform>();
    w.get<Transform>(rack)->position = {0, 0, -20};
    const e::Entity shelf = box(w, {1, 0, 0}, {1, 2, 0.5f}, false);
    w.get<Transform>(shelf)->scale = {2, 1, 3};
    w.get<p::Collider>(shelf)->center = {0.5f, 1, 0.25f};
    JAGE_CHECK(e::set_parent(w, shelf, rack));
    p::sync(w);
    JAGE_CHECK(p::raycast(w, {11.5f, 5, 0.75f}, {0, -1, 0}, 10, h) && near_to(h.distance, 3));
    JAGE_CHECK(p::raycast(w, {10.1f, 5, 1.4f}, {0, -1, 0}, 10, h) && p::raycast(w, {11.9f, 5, 0.1f}, {0, -1, 0}, 10, h));
    JAGE_CHECK(!p::raycast(w, {11.5f, 5, 1.7f}, {0, -1, 0}, 10, h) && !p::raycast(w, {11.5f, 5, -0.2f}, {0, -1, 0}, 10, h) && !p::raycast(w, {9.8f, 5, 0.75f}, {0, -1, 0}, 10, h) && !p::raycast(w, {12.2f, 5, 0.75f}, {0, -1, 0}, 10, h));
    JAGE_CHECK(p::raycast(w, {-10.6f, 5, 1}, {0, -1, 0}, 10, h) && near_to(h.distance, 4.25f) && p::raycast(w, {-9.4f, 5, 1}, {0, -1, 0}, 10, h));
    JAGE_CHECK(!p::raycast(w, {-11.3f, 5, 1}, {0, -1, 0}, 10, h) && !p::raycast(w, {-10, 5, 1.4f}, {0, -1, 0}, 10, h) && !p::raycast(w, {-10, 5, -1}, {0, -1, 0}, 10, h) && !p::raycast(w, {-10, 5, 0}, {0, -1, 0}, 10, h));
    JAGE_CHECK(p::raycast(w, {2, 5, -19}, {0, -1, 0}, 10, h) && near_to(h.distance, 3));
    JAGE_CHECK(!p::raycast(w, {0.8f, 5, -19}, {0, -1, 0}, 10, h) && !p::raycast(w, {2, 5, -18.3f}, {0, -1, 0}, 10, h) && !p::raycast(w, {2, 5, -20.2f}, {0, -1, 0}, 10, h) && !p::raycast(w, {2, 5, 1}, {0, -1, 0}, 10, h));
    p::release(w);
}

// Bug: a Csg collider whose combine was still being built reported an Error on every sync until the result came.
JAGE_TEST(shapes, a_csg_collider_waits_for_its_combine_silently_and_a_wrong_one_is_reported_once) {
    p::link_physics_components();
    jage::csg::link_csg_components();
    Collected got;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&collect, &got);
    {
        e::World w;
        p::Hit h;
        auto top = [&](float x, float z) { return p::raycast(w, {x, 50, z}, {0, -1, 0}, 100, h) ? 50 - h.distance : -1000.0f; };
        // pending: no line and no body over the syncs before the result, the body on the first sync after it
        const e::Entity tower = greybox(w, {0, 0, 0}, {0, 1, 0});
        for (int i = 0; i < 3; ++i) p::sync(w);
        JAGE_CHECK(got.lines.empty() && !p::body_state(w, tower).exists && top(0, 0) < -10);
        jage::csg::update_combines(w, true);
        p::sync(w);
        JAGE_CHECK(got.lines.empty() && p::body_state(w, tower).exists && near(top(0, 0), 2, 1e-3f));
        // one line each over four syncs: no CSG, a nested combine, collider None, no brushes, a failed combine (the CSG's own error only)
        const e::Entity stray = box(w, {20, 0, 0}, {1, 1, 1}, false);
        w.get<p::Collider>(stray)->shape = p::ShapeKind::Csg;
        const e::Entity host = w.create<Transform, jage::csg::CsgCombine>();
        w.get<Transform>(host)->position = {40, 0, 0};
        const e::Entity inner = greybox(w, {0, 0, 0}, {0, 1, 0});
        JAGE_CHECK(e::set_parent(w, inner, host));
        const e::Entity plain = greybox(w, {80, 0, 0}, {0, 1, 0});
        w.get<jage::csg::CsgCombine>(plain)->collider = jage::csg::CsgCollider::None;
        const e::Entity hollow = w.create<Transform, jage::csg::CsgCombine, p::Collider>();
        w.get<Transform>(hollow)->position = {100, 0, 0};
        w.get<jage::csg::CsgCombine>(hollow)->collider = jage::csg::CsgCollider::Exact;
        w.get<p::Collider>(hollow)->shape = p::ShapeKind::Csg;
        const e::Entity broken = greybox(w, {60, 0, 0}, {std::numeric_limits<float>::quiet_NaN(), 1, 0});
        for (int i = 0; i < 4; ++i) { jage::csg::update_combines(w, true); p::sync(w); }
        for (const std::string& l : got.lines) std::printf("    %s\n", l.c_str());
        JAGE_CHECK(got.lines.size() == 5 && has_line(got, "entity " + std::to_string(stray.index) + ": a Csg collider's entity has neither a CsgCombine nor a CsgBody"));
        JAGE_CHECK(has_line(got, "a Csg collider on a nested CsgCombine: the root combine holds the result") && has_line(got, "entity " + std::to_string(plain.index) + ": a Csg collider on a CsgCombine whose collider is None"));
        JAGE_CHECK(has_line(got, "entity " + std::to_string(hollow.index) + ": a Csg collider is empty: the CSG result has no volume") && has_line(got, "csg: CsgCombine " + std::to_string(broken.id()) + ": a vertex is not finite"));
        JAGE_CHECK(!has_line(got, "entity " + std::to_string(broken.index) + ":"));
        JAGE_CHECK(jage::csg::combine_status(w, broken) == jage::csg::CombineStatus::Failed && jage::csg::combine_status(w, inner) == jage::csg::CombineStatus::Nested && jage::csg::combine_status(w, stray) == jage::csg::CombineStatus::NotACombine && jage::csg::combine_status(w, tower) == jage::csg::CombineStatus::Ready);
        JAGE_CHECK(!p::body_state(w, broken).exists && !p::body_state(w, stray).exists && !p::body_state(w, plain).exists && !p::body_state(w, hollow).exists && p::body_state(w, tower).exists);
        jage::csg::release_combines(w);
        p::release(w);
    }
    jage::core::set_diagnostic_sink(previous, previous_user);
}

namespace {
struct SeamRun {
    std::uint64_t hash = 0;
    bool resting = true;
};
// A floor of six greybox tiles (CSG combines with exact colliders) and four boxes tumbling over its seams. Tile `arrival[k]` has its result at step k, as if its job had
// finished then: until then its brush is not finite, so the combine fails and the physics waits for it with the tile's slot reserved; `natural` lets the jobs finish as they do.
SeamRun seam_run(const std::array<int, 6>& arrival, unsigned workers, bool natural) {
    p::link_physics_components();
    jage::csg::link_csg_components();
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(workers);
    SeamRun run;
    Collected failures;  // the CSG says once per tile that its brush is not finite
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&collect, &failures);
    {
        e::World w;
        std::vector<e::Entity> tiles, brushes;
        for (int i = 0; i < 6; ++i) {
            const float x = natural ? 0.0f : std::numeric_limits<float>::quiet_NaN();
            tiles.push_back(greybox(w, {static_cast<float>(i % 3 - 1) * 4, -0.5f, static_cast<float>(i / 3) * 4 - 2}, {x, 0, 0}, {4, 1, 4}));
            brushes.push_back(e::Entity::from_id(e::children_of(w, tiles.back())[0].id));
        }
        struct Start { p::Vec3 at, velocity, spin; };
        const Start starts[4] = {{{-2, 3.0f, 0}, {1.5f, 0, 0.7f}, {1, 2, 3}}, {{2, 3.8f, 0.1f}, {-1.5f, 0, 0.4f}, {3, 1, -2}}, {{0, 4.6f, -2}, {0.5f, 0, 1}, {-2, 1, 1}}, {{0.2f, 5.4f, 1.9f}, {0, 0, -1}, {1, -3, 1}}};
        std::vector<e::Entity> boxes;
        for (const Start& s : starts) {
            const e::Entity b = box(w, s.at, {1, 1, 1}, true, 1);
            w.get<p::RigidBody>(b)->linear_velocity = s.velocity;
            w.get<p::RigidBody>(b)->angular_velocity = s.spin;
            boxes.push_back(b);
        }
        for (int step = 0; step < 300; ++step) {
            if (natural) jage::csg::update_combines(w, step == 20);
            else if (step < 6) { w.get<Transform>(brushes[static_cast<std::size_t>(arrival[static_cast<std::size_t>(step)])])->position = {0, 0, 0}; jage::csg::update_combines(w, true); }
            p::step(w, 1.0f / 60);
            for (const e::Entity b : boxes) {
                const p::BodyState s = p::body_state(w, b);
                run.hash = jage::core::xxh64(&s.position, sizeof s.position, run.hash);
                run.hash = jage::core::xxh64(&s.rotation, sizeof s.rotation, run.hash);
                run.hash = jage::core::xxh64(&s.linear_velocity, sizeof s.linear_velocity, run.hash);
                run.hash = jage::core::xxh64(&s.angular_velocity, sizeof s.angular_velocity, run.hash);
            }
        }
        for (const e::Entity b : boxes) run.resting = run.resting && near(p::body_state(w, b).position.y, 0.5f, 0.05f);
        jage::csg::release_combines(w);
        p::release(w);
    }
    jage::core::set_diagnostic_sink(previous, previous_user);
    jage::jobs::stop();
    return run;
}
}  // namespace

// Bug: a CSG combine's collider entered the physics when its job finished, so its body id, and with it the order Jolt solves its contacts in,
// followed the jobs' finish order and a hull touching two greybox pieces moved differently from run to run.
JAGE_TEST(determinism, a_csg_colliders_body_id_does_not_follow_the_finish_order_of_its_job) {
    const std::array<std::array<int, 6>, 4> orders = {{{0, 1, 2, 3, 4, 5}, {5, 4, 3, 2, 1, 0}, {3, 0, 5, 1, 4, 2}, {2, 5, 1, 4, 0, 3}}};
    std::set<std::uint64_t> forced;
    bool resting = true;
    for (const unsigned workers : {1u, 4u})
        for (const std::array<int, 6>& order : orders) {
            const SeamRun r = seam_run(order, workers, false);
            std::printf("  arrival %d%d%d%d%d%d, %u workers: hash %016llx\n", order[0], order[1], order[2], order[3], order[4], order[5], workers, static_cast<unsigned long long>(r.hash));
            forced.insert(r.hash);
            resting = resting && r.resting;
        }
    std::set<std::uint64_t> natural;
    for (int i = 0; i < 6; ++i) {
        const SeamRun r = seam_run({0, 1, 2, 3, 4, 5}, i % 2 == 0 ? 4u : 1u, true);
        natural.insert(r.hash);
        resting = resting && r.resting;
    }
    std::printf("  %zu hashes over 8 forced arrival orders and worker counts, %zu over 6 runs with the jobs finishing as they do\n", forced.size(), natural.size());
    JAGE_CHECK(resting);
    JAGE_CHECK(forced.size() == 1);
    JAGE_CHECK(natural.size() == 1 && *natural.begin() == *forced.begin());
}

// A collider that waits for its CSG result holds the body id its body will take, and gives it back when its entity goes, also when no body is left.
JAGE_TEST(determinism, a_waiting_csg_collider_holds_its_body_id_and_gives_it_back_when_it_goes) {
    p::link_physics_components();
    jage::csg::link_csg_components();
    e::World w;
    const e::Entity first = greybox(w, {0, 0, 0}, {0, 1, 0});
    const e::Entity second = greybox(w, {10, 0, 0}, {0, 1, 0});
    p::sync(w);
    p::sync(w);
    JAGE_CHECK(p::stats(w).body_slots == 2 && p::stats(w).bodies == 0);
    jage::csg::update_combines(w, true);
    p::sync(w);
    JAGE_CHECK(p::stats(w).body_slots == 2 && p::stats(w).bodies == 2);
    e::destroy_subtree(w, first);
    p::sync(w);
    JAGE_CHECK(p::stats(w).body_slots == 1 && p::stats(w).bodies == 1 && p::body_state(w, second).exists);
    // an entity destroyed while its result is pending leaves nothing reserved, with no body left in the world either
    const e::Entity waiting = greybox(w, {20, 0, 0}, {0, 1, 0});
    p::sync(w);
    JAGE_CHECK(p::stats(w).body_slots == 2 && p::stats(w).bodies == 1);
    e::destroy_subtree(w, waiting);
    e::destroy_subtree(w, second);
    p::sync(w);
    JAGE_CHECK(p::stats(w).body_slots == 0 && p::stats(w).bodies == 0);
    const e::Entity alone = greybox(w, {30, 0, 0}, {0, 1, 0});
    p::sync(w);
    JAGE_CHECK(p::stats(w).body_slots == 1 && p::stats(w).bodies == 0);
    e::destroy_subtree(w, alone);
    p::sync(w);
    JAGE_CHECK(p::stats(w).body_slots == 0);
    jage::csg::release_combines(w);
    p::release(w);
}

namespace {
// The index and the sequence number of a body's Jolt id (BodyID: index in bits 0 to 22, sequence number from bit 23); an entity without a body has index 0x7fffff.
std::uint32_t index_of(e::World& w, e::Entity body) { return p::detail::body_id_of(w, body) & 0x7fffffu; }
std::uint32_t sequence_of(e::World& w, e::Entity body) { return p::detail::body_id_of(w, body) >> 23; }
}  // namespace

// The body ids: entity order within a sync, an entity keeps its index when its body is remade (a motion change, a rebuild that failed and then builds), and an index released in a sync goes to the next entity.
JAGE_TEST(determinism, a_body_keeps_its_id_index_when_it_is_remade_and_a_released_index_goes_to_the_next_entity) {
    p::link_physics_components();
    jage::csg::link_csg_components();
    Collected got;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&collect, &got);
    {
        e::World w;
        const e::Entity a = box(w, {0, 0, 0}, {1, 1, 1}, false), b = box(w, {5, 0, 0}, {1, 1, 1}, false), c = box(w, {10, 0, 0}, {1, 1, 1}, false);
        p::sync(w);
        JAGE_CHECK(index_of(w, a) == 0 && index_of(w, b) == 1 && index_of(w, c) == 2 && sequence_of(w, b) == 1);
        // a motion change remakes the body at its index with the next sequence number
        w.add(b, e::type_id<p::RigidBody>());
        w.get<p::RigidBody>(b)->motion = p::MotionType::Kinematic;
        p::sync(w);
        JAGE_CHECK(index_of(w, b) == 1 && sequence_of(w, b) == 2 && index_of(w, a) == 0 && index_of(w, c) == 2 && p::stats(w).body_slots == 3 && p::stats(w).bodies == 3);
        // a rebuild that fails takes the body and keeps the slot; the body returns at its index once the shape builds
        w.get<p::Collider>(b)->shape = p::ShapeKind::Csg;
        p::sync(w);
        JAGE_CHECK(!p::body_state(w, b).exists && p::stats(w).body_slots == 3 && p::stats(w).bodies == 2 && got.lines.size() == 1);
        w.get<p::Collider>(b)->shape = p::ShapeKind::Box;
        p::sync(w);
        JAGE_CHECK(index_of(w, b) == 1 && sequence_of(w, b) == 3 && p::stats(w).bodies == 3 && got.lines.size() == 1);
        // two entities go and two arrive in one sync: the index released last goes to the lower entity id of the new ones
        w.destroy(a);
        w.destroy(c);
        const e::Entity d = box(w, {15, 0, 0}, {1, 1, 1}, false), f = box(w, {20, 0, 0}, {1, 1, 1}, false);
        p::sync(w);
        const e::Entity lower = d.id() < f.id() ? d : f, higher = d.id() < f.id() ? f : d;
        JAGE_CHECK(index_of(w, lower) == 2 && index_of(w, higher) == 0 && index_of(w, b) == 1 && p::stats(w).body_slots == 3);
        p::release(w);
    }
    jage::core::set_diagnostic_sink(previous, previous_user);
}

// Out of body ids: one line per entity however many syncs it waits, and the body is made when an id frees.
JAGE_TEST(determinism, a_world_out_of_body_ids_says_so_once_per_entity_and_builds_the_body_when_an_id_frees) {
    p::link_physics_components();
    Collected got;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&collect, &got);
    {
        e::World w;
        p::detail::limit_body_ids(w, 2);
        const e::Entity a = box(w, {0, 0, 0}, {1, 1, 1}, false), b = box(w, {5, 0, 0}, {1, 1, 1}, false), c = box(w, {10, 0, 0}, {1, 1, 1}, false), d = box(w, {15, 0, 0}, {1, 1, 1}, false);
        for (int i = 0; i < 5; ++i) p::sync(w);
        JAGE_CHECK(p::stats(w).bodies == 2 && p::stats(w).body_slots == 2 && got.lines.size() == 2);
        JAGE_CHECK(has_line(got, "entity " + std::to_string(c.index) + ": the physics world is full") && has_line(got, "entity " + std::to_string(d.index) + ": the physics world is full"));
        // an id frees: the lower entity id of the two waiting takes it, and nothing more is said about either
        w.destroy(a);
        for (int i = 0; i < 3; ++i) p::sync(w);
        JAGE_CHECK(p::body_state(w, c).exists && !p::body_state(w, d).exists && p::stats(w).bodies == 2 && got.lines.size() == 2);
        w.destroy(b);
        for (int i = 0; i < 3; ++i) p::sync(w);
        JAGE_CHECK(p::body_state(w, d).exists && p::stats(w).bodies == 2 && p::stats(w).body_slots == 2 && got.lines.size() == 2);
        p::release(w);
    }
    jage::core::set_diagnostic_sink(previous, previous_user);
}

// Bug: a combine's collider mode was not in the retry key, so None to Exact never built the body and Exact to Convex kept the shape.
JAGE_TEST(shapes, a_csg_collider_is_tried_again_when_its_mode_or_reason_changes_and_a_long_wait_is_named) {
    p::link_physics_components();
    jage::csg::link_csg_components();
    Collected got;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&collect, &got);
    {
        e::World w;
        const auto settle = [&] { jage::csg::update_combines(w, true); p::sync(w); };
        const auto count = [&](std::string_view text) { return std::count_if(got.lines.begin(), got.lines.end(), [&](const std::string& l) { return l.find(text) != std::string::npos; }); };
        // a CsgBody before its source waits without a line; the body comes once csg.bodies ran
        const e::Entity slab = w.create<Transform, jage::csg::CsgBody, p::Collider>();
        w.get<Transform>(slab)->position = {60, 0, 0};
        w.get<jage::csg::CsgBody>(slab)->source = {jage::csg::CsgShapeKind::Box, {4, 1, 4}, 24, {}};
        w.get<p::Collider>(slab)->shape = p::ShapeKind::Csg;
        for (int i = 0; i < 3; ++i) p::sync(w);
        JAGE_CHECK(got.lines.empty() && !p::body_state(w, slab).exists);
        jage::csg::update(w, true);
        p::sync(w);
        JAGE_CHECK(got.lines.empty() && p::body_state(w, slab).exists);
        // None, then Exact at run time: the body on the next sync; Exact to Convex builds a new shape
        const e::Entity plain = greybox(w, {0, 0, 0}, {0, 1, 0});
        w.get<jage::csg::CsgCombine>(plain)->collider = jage::csg::CsgCollider::None;
        settle();
        const std::string none = "entity " + std::to_string(plain.index) + ": a Csg collider on a CsgCombine whose collider is None";
        JAGE_CHECK(count(none) == 1 && !p::body_state(w, plain).exists);
        w.get<jage::csg::CsgCombine>(plain)->collider = jage::csg::CsgCollider::Exact;
        settle();
        JAGE_CHECK(p::body_state(w, plain).exists && got.lines.size() == 1);
        const std::uint32_t builds = p::stats(w).shape_builds;
        w.get<jage::csg::CsgCombine>(plain)->collider = jage::csg::CsgCollider::Convex;
        settle();
        JAGE_CHECK(p::stats(w).shape_builds > builds && p::body_state(w, plain).exists);
        // a failure after the shape built in between is reported again
        w.get<jage::csg::CsgCombine>(plain)->collider = jage::csg::CsgCollider::None;
        settle();
        JAGE_CHECK(count(none) == 2 && !p::body_state(w, plain).exists);
        // a changed reason on the same body is a new line: empty, then None
        const e::Entity hollow = w.create<Transform, jage::csg::CsgCombine, p::Collider>();
        w.get<Transform>(hollow)->position = {100, 0, 0};
        w.get<jage::csg::CsgCombine>(hollow)->collider = jage::csg::CsgCollider::Exact;
        w.get<p::Collider>(hollow)->shape = p::ShapeKind::Csg;
        settle();
        settle();
        JAGE_CHECK(count("entity " + std::to_string(hollow.index) + ": a Csg collider is empty") == 1);
        w.get<jage::csg::CsgCombine>(hollow)->collider = jage::csg::CsgCollider::None;
        settle();
        JAGE_CHECK(count("entity " + std::to_string(hollow.index) + ": a Csg collider on a CsgCombine whose collider is None") == 1 && got.lines.size() == 4);
        // a combine nobody evaluates: one line naming csg.combines after 120 syncs, none before and none after
        const e::Entity idle = greybox(w, {140, 0, 0}, {0, 1, 0});
        const std::string waits = "entity " + std::to_string(idle.index) + ": a Csg collider waits for its CSG result: csg.combines has not evaluated it in 120 syncs";
        for (int i = 0; i < 120; ++i) p::sync(w);
        JAGE_CHECK(count(waits) == 0);
        for (int i = 0; i < 200; ++i) p::sync(w);
        for (const std::string& l : got.lines) std::printf("    %s\n", l.c_str());
        JAGE_CHECK(count(waits) == 1 && got.lines.size() == 5 && !p::body_state(w, idle).exists);
        jage::csg::release(w);
        jage::csg::release_combines(w);
        p::release(w);
    }
    jage::core::set_diagnostic_sink(previous, previous_user);
}

JAGE_TEST(shapes, the_first_collider_bind_survives_a_held_import) {
    namespace pf = jage::platform;
    using jage::core::json::Value;
    constexpr std::uint64_t kMesh = 0x5e1fc011de000002ull;
    const jage::test::TempDir root_tmp_1("physics-document-meshes", false);
    const std::string& root = root_tmp_1.path();
    JAGE_CHECK(pf::create_directories(pf::join(root, "assets/colliders")));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "5e1fc011de000002", "path": "colliders/fixed.gltf", "licence": "proprietary", "settings": {}}]})"));
    jage::scene::Document doc;
    jage::core::json::Object c;
    c.emplace_back("shape", Value(std::string("Mesh")));
    c.emplace_back("mesh", Value(std::string("5e1fc011de000002")));
    doc.create("floor", jage::scene::LocalId{}).components["Collider"] = Value(std::move(c));
    std::set<std::uint64_t> bound;
    std::vector<std::string> issues;
    JAGE_CHECK(pf::copy_file(pf::join(JAGE_COLLIDERS_FIXTURE, "assets/colliders/pair.gltf"), pf::join(root, "assets/colliders/fixed.gltf")));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    jage::test::HeldImport held("colliders/fixed.gltf");
    {
        const jage::core::FrameThread frame("collider bind");
        JAGE_CHECK(!p::bind_document_meshes(db, doc, bound, issues));
    }
    JAGE_CHECK(held.entered() && !p::mesh_bound(kMesh) && issues.empty() && bound.empty());
    held.release();
    const jage::test::HangDeadline deadline(15);
    while (!db.idle() && deadline.open()) pf::sleep_ns(1'000'000);
    JAGE_CHECK(p::mesh_bound(kMesh) && jage::core::frame_load_waits().count == 0);
    // both primitives in one triangle list: the boxes at x -2 to -1 and 1 to 2 are hit, the gap between them is not
    e::World w;
    p::Hit h;
    const e::Entity floor = box(w, {0, 0, 0}, {1, 1, 1}, false);
    w.get<p::Collider>(floor)->shape = p::ShapeKind::Mesh;
    w.get<p::Collider>(floor)->mesh.id = kMesh;
    p::sync(w);
    JAGE_CHECK(p::raycast(w, {-1.5f, 5, 0}, {0, -1, 0}, 10, h) && near(h.distance, 4, 1e-3f));
    JAGE_CHECK(p::raycast(w, {1.5f, 5, 0}, {0, -1, 0}, 10, h) && near(h.distance, 4, 1e-3f) && !p::raycast(w, {0, 5, 0}, {0, -1, 0}, 10, h));
    p::release(w);
    (void)pf::remove_directory(root);
}

// Bug: only a renderer bound the model a CsgBody starts as, so a bake and a server had the body empty and said nothing.
JAGE_TEST(shapes, document_meshes_bind_the_model_a_csg_body_starts_as_and_name_one_that_is_not_closed) {
    namespace pf = jage::platform;
    using jage::core::json::Object;
    using jage::core::json::Value;
    const jage::test::TempDir dir("physics-document-bodies", false);
    JAGE_CHECK(pf::create_directories(dir.child("assets")));
    JAGE_CHECK(pf::write_text(dir.child("assets.manifest.json"),
        R"({"version":1,"default_licence":"CC0","entries":[{"id":"5e1fc011de000011","path":"wall.obj"},{"id":"5e1fc011de000012","path":"pane.obj"}]})"));
    JAGE_CHECK(pf::write_text(dir.child("assets/wall.obj"), jage::test::closed_box_obj(1, 4, 8)));
    JAGE_CHECK(pf::write_text(dir.child("assets/pane.obj"), "v -1 0 -1\nv 1 0 -1\nv 1 0 1\nv -1 0 1\nf 1 4 3 2\n"));
    jage::scene::Document doc;
    doc.set_name("yard");
    for (const auto& [name, mesh] : {std::pair{"Wall", "5e1fc011de000011"}, {"Shard", "5e1fc011de000012"}, {"Splinter", "5e1fc011de000012"}})
        doc.create(name, {}).components["CsgBody"] = Value(Object{{"source", Value(Object{{"kind", Value("Mesh")}, {"mesh", Value(mesh)}})}});
    jage::assets::Database db(dir.path());
    JAGE_CHECK(db.open());
    static std::vector<std::string> said;
    said.clear();
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void*) { if (d.severity == jage::core::Severity::Warning && d.subsystem == "csg") said.emplace_back(d.message); }, nullptr);
    std::vector<std::string> issues;
    for (int load = 0; load < 2; ++load) {
        std::set<std::uint64_t> bound;
        JAGE_CHECK(p::bind_document_meshes(db, doc, bound, issues) && issues.empty());
    }
    jage::core::set_diagnostic_sink(before, before_user);
    for (const std::string& line : said) std::printf("    %s\n", line.c_str());
    jage::csg::Solid solid;
    JAGE_CHECK(jage::csg::find_mesh(0x5e1fc011de000011ull, solid) && near(static_cast<float>(solid.volume()), 32, 1e-3f));
    JAGE_CHECK(!jage::csg::find_mesh(0x5e1fc011de000012ull, solid));
    JAGE_CHECK(said.size() == 1 && said[0].contains("yard") && said[0].contains("\"Shard\"") && said[0].contains("pane.obj"));
}

// Bug (review): the model of a CsgBody that the project lists and does not have passed for one still being imported, which refused the document.
JAGE_TEST(shapes, a_csg_body_whose_model_file_is_gone_refuses_no_document) {
    namespace pf = jage::platform;
    using jage::core::json::Object;
    using jage::core::json::Value;
    const jage::test::TempDir dir("physics-document-body-gone", false);
    JAGE_CHECK(pf::create_directories(dir.child("assets")));
    JAGE_CHECK(pf::write_text(dir.child("assets.manifest.json"), R"({"version":1,"default_licence":"CC0","entries":[{"id":"5e1fc011de000013","path":"gone.obj"}]})"));
    jage::scene::Document doc;
    doc.set_name("yard");
    doc.create("Wall", {}).components["CsgBody"] = Value(Object{{"source", Value(Object{{"kind", Value("Mesh")}, {"mesh", Value("5e1fc011de000013")}})}});
    jage::assets::Database db(dir.path());
    JAGE_CHECK(db.open());
    std::set<std::uint64_t> bound;
    std::vector<std::string> issues;
    JAGE_CHECK(p::bind_document_meshes(db, doc, bound, issues) && issues.empty());
    JAGE_CHECK(jage::csg::mesh_refused(0x5e1fc011de000013ull) && p::collider_meshes_to_read(db, doc, bound).empty());
}

// A frame leaves the import of a body's model to a job, and what reads it holds the bodies of a world.
JAGE_TEST(shapes, the_first_bind_of_a_csg_bodys_model_survives_a_held_import) {
    namespace pf = jage::platform;
    using jage::core::json::Object;
    using jage::core::json::Value;
    constexpr std::uint64_t kModel = 0x5e1fc011de000014ull;
    const jage::test::TempDir dir("physics-document-body-held", false);
    JAGE_CHECK(pf::create_directories(dir.child("assets")));
    JAGE_CHECK(pf::write_text(dir.child("assets.manifest.json"), R"({"version":1,"default_licence":"CC0","entries":[{"id":"5e1fc011de000014","path":"held.obj"}]})"));
    JAGE_CHECK(pf::write_text(dir.child("assets/held.obj"), jage::test::closed_box_obj(1, 4, 8)));
    jage::scene::Document doc;
    doc.create("Wall", {}).components["CsgBody"] = Value(Object{{"source", Value(Object{{"kind", Value("Mesh")}, {"mesh", Value("5e1fc011de000014")}})}});
    jage::assets::Database db(dir.path());
    JAGE_CHECK(db.open());
    std::set<std::uint64_t> bound;
    std::vector<std::string> issues;
    jage::test::HeldImport held("held.obj");
    {
        const jage::core::FrameThread frame("body bind");
        JAGE_CHECK(!p::bind_document_meshes(db, doc, bound, issues));
    }
    JAGE_CHECK(held.entered() && jage::csg::reads_mesh(kModel) && issues.empty() && bound.empty());
    held.release();
    const jage::test::HangDeadline deadline(15);
    while (jage::csg::reads_mesh(kModel) && deadline.open()) pf::sleep_ns(1'000'000);
    JAGE_CHECK(jage::csg::mesh_bound(kModel) && jage::core::frame_load_waits().count == 0);
}

// Bug: a mesh asset that did not load still joined `bound`, so a document naming it after the asset was fixed got no shape.
JAGE_TEST(shapes, document_meshes_bind_every_primitive_and_a_mesh_that_failed_binds_once_it_is_fixed) {
    namespace pf = jage::platform;
    using jage::core::json::Value;
    constexpr std::uint64_t kMesh = 0x5e1fc011de000001ull;
    const jage::test::TempDir root_tmp_1("physics-document-meshes", false);
    const std::string& root = root_tmp_1.path();
    JAGE_CHECK(pf::create_directories(pf::join(root, "assets/colliders")));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "5e1fc011de000001", "path": "colliders/fixed.gltf", "licence": "proprietary", "settings": {}}]})"));
    jage::scene::Document doc;
    jage::core::json::Object c;
    c.emplace_back("shape", Value(std::string("Mesh")));
    c.emplace_back("mesh", Value(std::string("5e1fc011de000001")));
    doc.create("floor", jage::scene::LocalId{}).components["Collider"] = Value(std::move(c));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    std::set<std::uint64_t> bound;
    std::vector<std::string> issues;
    // the glTF not there yet: named in issues, not bound
    JAGE_CHECK(!p::bind_document_meshes(db, doc, bound, issues) && issues.size() == 1 && bound.empty());
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(pf::read_file(pf::join(JAGE_COLLIDERS_FIXTURE, "assets/colliders/pair.gltf"), bytes) && pf::write_file(pf::join(root, "assets/colliders/fixed.gltf"), bytes));
    db.scan();
    issues.clear();
    JAGE_CHECK(p::bind_document_meshes(db, doc, bound, issues) && issues.empty() && bound.contains(kMesh));
    // both primitives in one triangle list: the boxes at x -2 to -1 and 1 to 2 are hit, the gap between them is not
    e::World w;
    p::Hit h;
    const e::Entity floor = box(w, {0, 0, 0}, {1, 1, 1}, false);
    w.get<p::Collider>(floor)->shape = p::ShapeKind::Mesh;
    w.get<p::Collider>(floor)->mesh.id = kMesh;
    p::sync(w);
    JAGE_CHECK(p::raycast(w, {-1.5f, 5, 0}, {0, -1, 0}, 10, h) && near(h.distance, 4, 1e-3f));
    JAGE_CHECK(p::raycast(w, {1.5f, 5, 0}, {0, -1, 0}, 10, h) && near(h.distance, 4, 1e-3f) && !p::raycast(w, {0, 5, 0}, {0, -1, 0}, 10, h));
    p::release(w);
    (void)pf::remove_directory(root);
}

// Jolt's hull holds at most 256 vertices: a Convex collider over more points is a coarser hull inside them, never an error.
JAGE_TEST(shapes, a_convex_collider_over_more_than_256_hull_points_is_a_coarser_hull_and_no_error) {
    p::link_physics_components();
    Collected got;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&collect, &got);
    // a unit sphere's Fibonacci points, every one a vertex of their hull
    auto sphere = [](int n) {
        std::vector<p::Vec3> out;
        for (int i = 0; i < n; ++i) {
            const float y = 1 - 2 * (static_cast<float>(i) + 0.5f) / static_cast<float>(n), r = std::sqrt(1 - y * y), a = static_cast<float>(i) * 2.39996323f;
            out.push_back({r * std::cos(a), y, r * std::sin(a)});
        }
        return out;
    };
    // the deepest a ray toward the centre lands inside the unit sphere, over 400 directions
    auto deepest = [&](int n) {
        e::World w;
        const e::Entity hull = box(w, {0, 0, 0}, {1, 1, 1}, false);
        w.get<p::Collider>(hull)->shape = p::ShapeKind::Convex;
        p::ShapeData d;
        d.points = sphere(n);
        p::set_shape_data(w, hull, d);
        p::sync(w);
        float worst = -1;
        p::Hit h;
        for (const p::Vec3& dir : sphere(400)) {
            if (!p::raycast(w, {dir.x * 5, dir.y * 5, dir.z * 5}, {-dir.x, -dir.y, -dir.z}, 10, h)) return 10.0f;
            worst = std::max(worst, 1 - (5 - h.distance));
        }
        p::release(w);
        return worst;
    };
    // 2000 points give a hull about as deep as 200 do (measured 0.0157 and 0.0170 m): their own hull would lie far closer
    const float few = deepest(200), capped = deepest(2000);
    std::printf("    200 points: %.4f, 2000 points: %.4f\n", static_cast<double>(few), static_cast<double>(capped));
    JAGE_CHECK(capped > few / 2 && capped < 0.05f && got.lines.empty());
    jage::core::set_diagnostic_sink(previous, previous_user);
}

namespace {
const p::Vec3 kQuad[] = {{-2, 0, -2}, {2, 0, -2}, {2, 0, 2}, {-2, 0, 2}};
const std::uint32_t kQuadIndices[] = {0, 2, 1, 0, 3, 2};
}  // namespace

// A world that steps without a scene flow keeps the scene mesh its collider names through a release; a mesh no world names goes.
JAGE_TEST(shapes, a_world_without_a_scene_flow_keeps_the_scene_mesh_its_collider_names_through_a_release) {
    p::link_physics_components();
    constexpr std::uint64_t kNamed = 0x5e1ea5e0000005a1ull, kUnnamed = 0x5e1ea5e0000005a2ull;
    p::bind_mesh(kNamed, kQuad, kQuadIndices, p::MeshOwner::Scenes);
    p::bind_mesh(kUnnamed, kQuad, kQuadIndices, p::MeshOwner::Scenes);
    e::World w;
    const e::Entity floor = box(w, {0, 0, 0}, {1, 1, 1}, false);
    w.get<p::Collider>(floor)->shape = p::ShapeKind::Mesh;
    w.get<p::Collider>(floor)->mesh.id = kNamed;
    p::sync(w);
    jage::scene::AssetUsers users(p::scene_mesh_ids());
    JAGE_CHECK(p::release_unused_meshes(users) == 1 && p::mesh_bound(kNamed) && !p::mesh_bound(kUnnamed));
    p::release(w);
    JAGE_CHECK(p::release_unused_meshes(users = jage::scene::AssetUsers(p::scene_mesh_ids())) == 1 && !p::mesh_bound(kNamed));
}

// A world a bake fills is walked by no release; the meshes it names stay while a hold names them.
JAGE_TEST(shapes, a_release_leaves_a_bakes_world_and_its_held_meshes_alone) {
    constexpr std::uint64_t kNamed = 0x5e1ea5e0000005d1ull;
    p::link_physics_components();
    p::bind_mesh(kNamed, kQuad, kQuadIndices, p::MeshOwner::Scenes);
    e::World w;
    p::mark_bake_world(w);
    const e::Entity floor = box(w, {0, 0, 0}, {1, 1, 1}, false);
    w.get<p::Collider>(floor)->shape = p::ShapeKind::Mesh;
    w.get<p::Collider>(floor)->mesh.id = kNamed;
    {
        const p::MeshHold outer({kNamed});
        { const p::MeshHold inner({kNamed}); }
        p::sync(w);
        jage::scene::AssetUsers users(std::vector<std::uint64_t>{kNamed});
        JAGE_CHECK(p::release_unused_meshes(users) == 0 && users.rows == 0 && p::mesh_bound(kNamed) && p::body_state(w, floor).exists);
    }
    jage::scene::AssetUsers users(std::vector<std::uint64_t>{kNamed});
    JAGE_CHECK(p::release_unused_meshes(users) == 1 && users.rows == 0 && !p::mesh_bound(kNamed));
    p::release(w);
}

// A release frees only its candidates: a scene mesh bound after they were taken stays, named or not.
JAGE_TEST(shapes, a_release_keeps_a_scene_mesh_bound_after_its_candidates_were_taken) {
    constexpr std::uint64_t kOld = 0x5e1ea5e0000005c1ull, kLate = 0x5e1ea5e0000005c2ull;
    p::bind_mesh(kOld, kQuad, kQuadIndices, p::MeshOwner::Scenes);
    jage::scene::AssetUsers users(p::scene_mesh_ids());
    p::bind_mesh(kLate, kQuad, kQuadIndices, p::MeshOwner::Scenes);
    JAGE_CHECK(p::release_unused_meshes(users) == 1 && !p::mesh_bound(kOld) && p::mesh_bound(kLate));
    jage::scene::AssetUsers rest(p::scene_mesh_ids());
    JAGE_CHECK(p::release_unused_meshes(rest) == 1 && !p::mesh_bound(kLate));
}

namespace {
void held_rebind(bool broken) {
    namespace pf = jage::platform;
    using jage::core::json::Value;
    const jage::test::TempDir dir("collider-rebind");
    const jage::assets::AssetId id{broken ? 0x5e1fc011de000005ull : 0x5e1fc011de000004ull};
    JAGE_CHECK(pf::create_directories(dir.child("assets")));
    JAGE_CHECK(pf::write_text(dir.child("assets.manifest.json"),
        R"({"version":1,"default_licence":"CC0","entries":[{"id":")" + id.str() + R"(","path":"ground.gltf"}]})"));
    if (broken) JAGE_CHECK(pf::write_text(dir.child("assets/ground.gltf"), "{"));
    else JAGE_CHECK(pf::copy_file(pf::join(JAGE_COLLIDERS_FIXTURE, "assets/colliders/pair.gltf"), dir.child("assets/ground.gltf")));
    jage::assets::Database db(dir.path());
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    jage::scene::Document doc;
    doc.create("ground", {}).components["Collider"] = Value(jage::core::json::Object{{"shape", Value("Mesh")}, {"mesh", Value(id.str())}});
    int calls = 0;
    p::set_mesh_binder([&](std::uint64_t mesh) {
        ++calls;
        std::set<std::uint64_t> bound;
        std::vector<std::string> issues;
        (void)p::bind_document_meshes(db, doc, bound, issues, p::MeshOwner::Scenes);
        return p::mesh_bound(mesh);
    });
    e::World w;
    const auto floor = box(w, {}, {1, 1, 1}, false);
    w.get<p::Collider>(floor)->shape = p::ShapeKind::Mesh;
    w.get<p::Collider>(floor)->mesh.id = id.value;
    const auto body = box(w, {1.5f, 3, 0}, {0.4f, 0.4f, 0.4f}, true);
    Collected got;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink(&collect, &got);
    jage::test::HeldImport held("ground.gltf");
    {
        const jage::core::FrameThread frame("bind collider");
        for (int i = 0; i < 3; ++i) p::step(w, 1.0f / 60);
    }
    JAGE_CHECK(held.entered() && calls == 1 && w.get_read<Transform>(body)->position.y == 3);
    held.release();
    const jage::test::HangDeadline wait(15);
    while (!db.idle() && wait.open()) pf::sleep_ns(1'000'000);
    for (int i = 0; i < 3; ++i) p::step(w, 1.0f / 60);
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(db.idle() && calls == 1 && w.get_read<Transform>(body)->position.y < 3);
    {
        const std::lock_guard lock(got.mutex);
        JAGE_CHECK(std::ranges::none_of(got.lines, [](const auto& line) { return line.contains("mesh asset of a collider is not bound"); }));
        if (broken) JAGE_CHECK(std::ranges::count_if(got.lines, [](const auto& line) { return line.contains("ground.gltf"); }) == 1);
    }
    if (broken) {
        JAGE_CHECK(!p::mesh_bound(id.value));
    } else {
        JAGE_CHECK(p::mesh_bound(id.value) && p::body_state(w, floor).exists);
        p::release(w);
        jage::scene::AssetUsers users(std::vector<std::uint64_t>{id.value});
        JAGE_CHECK(p::release_unused_meshes(users) == 1 && !p::mesh_bound(id.value));
        p::sync(w);
        JAGE_CHECK(calls == 2 && p::mesh_bound(id.value) && p::body_state(w, floor).exists);
    }
    p::set_mesh_binder(nullptr);
    p::release(w);
    jage::scene::AssetUsers rest(std::vector<std::uint64_t>{id.value});
    (void)p::release_unused_meshes(rest);
}
}  // namespace

JAGE_TEST(shapes, an_import_in_the_binder_can_bind_again_after_release) { held_rebind(false); }
JAGE_TEST(shapes, a_failed_floor_import_reports_once_and_ends_the_hold) { held_rebind(true); }

// A collider naming an unbound mesh asks the mesh binder once and builds its shape from what it bound.
JAGE_TEST(shapes, a_collider_naming_an_unbound_mesh_asks_the_binder_and_collides) {
    p::link_physics_components();
    constexpr std::uint64_t kMesh = 0x5e1ea5e0000005b1ull, kNever = 0x5e1ea5e0000005b2ull;
    std::vector<std::uint64_t> asked;
    p::set_mesh_binder([&](std::uint64_t id) {
        asked.push_back(id);
        if (id != kMesh) return false;
        p::bind_mesh(id, kQuad, kQuadIndices, p::MeshOwner::Scenes);
        return true;
    });
    e::World w;
    for (const auto& [id, x] : {std::pair<std::uint64_t, float>{kMesh, 0.0f}, {kNever, 20.0f}}) {
        const e::Entity floor = box(w, {x, 0, 0}, {1, 1, 1}, false);
        w.get<p::Collider>(floor)->shape = p::ShapeKind::Mesh;
        w.get<p::Collider>(floor)->mesh.id = id;
    }
    Collected got;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&collect, &got);
    p::sync(w);
    p::step(w, 1.0f / 60);
    jage::core::set_diagnostic_sink(previous, previous_user);
    p::Hit h;
    JAGE_CHECK(p::raycast(w, {0, 5, 0}, {0, -1, 0}, 10, h) && near(h.distance, 5, 1e-3f));
    JAGE_CHECK(std::count(asked.begin(), asked.end(), kMesh) == 1 && std::count(asked.begin(), asked.end(), kNever) == 1);
    p::set_mesh_binder(nullptr);
    p::release(w);
    jage::scene::AssetUsers none(p::scene_mesh_ids());
    (void)p::release_unused_meshes(none);
}

// Static Box and Convex colliders have zero convex radius so small spheres rest near authored edges without rolling off.
JAGE_TEST(shapes, a_static_box_and_hull_collide_at_their_authored_edges) {
    p::link_physics_components();
    const auto run = [](bool hull, float x) {
        e::World w;
        const e::Entity floor = box(w, {0, 0, 0}, {2, 1, 2}, false);
        if (hull) {
            w.get<p::Collider>(floor)->shape = p::ShapeKind::Convex;
            w.get<p::Collider>(floor)->size = {1, 1, 1};
            p::ShapeData d;
            for (const float sx : {-1.0f, 1.0f})
                for (const float sy : {-0.5f, 0.5f})
                    for (const float sz : {-1.0f, 1.0f}) d.points.push_back({sx, sy, sz});
            p::set_shape_data(w, floor, std::move(d));
        }
        const e::Entity b = w.create<Transform, p::RigidBody, p::Collider>();
        w.get<Transform>(b)->position = {x, 0.55f, 0};
        w.get<p::Collider>(b)->shape = p::ShapeKind::Sphere;
        w.get<p::Collider>(b)->size = {0.1f, 0.1f, 0.1f};
        for (int i = 0; i < 120; ++i) p::step(w, 1.0f / 60);
        const p::Vec3 at = w.get_read<Transform>(b)->position;
        p::release(w);
        return at;
    };
    for (const bool hull : {false, true}) {
        const p::Vec3 mid = run(hull, 0.0f), edge = run(hull, 0.98f);
        const float drift = std::fabs(edge.x - 0.98f), dy = edge.y - mid.y;
        std::printf("static %s: sphere 2 cm inside edge drifted %.5f m, dy %.5f m\n", hull ? "hull" : "box", static_cast<double>(drift), static_cast<double>(dy));
        JAGE_CHECK(drift < 1e-3f && std::fabs(dy) < 1e-4f);
    }
}

JAGE_TEST(shapes, kinematic_and_dynamic_boxes_and_hulls_keep_their_convex_radius_and_it_follows_a_motion_change) {
    p::link_physics_components();
    const auto slab = [](e::World& w, bool hull, p::MotionType motion) {
        const e::Entity s = w.create<Transform, p::RigidBody, p::Collider>();
        w.get<p::RigidBody>(s)->motion = motion;
        w.get<p::RigidBody>(s)->mass = 1e6f;
        w.get<p::RigidBody>(s)->gravity_scale = 0;
        p::Collider& c = *w.get<p::Collider>(s);
        if (hull) {
            c.shape = p::ShapeKind::Convex;
            c.size = {1, 1, 1};
            p::ShapeData d;
            for (const float sx : {-1.0f, 1.0f})
                for (const float sy : {-0.5f, 0.5f})
                    for (const float sz : {-1.0f, 1.0f}) d.points.push_back({sx, sy, sz});
            p::set_shape_data(w, s, std::move(d));
        } else {
            c.size = {2, 1, 2};
        }
        return s;
    };
    const auto ball = [](e::World& w) {
        const e::Entity b = w.create<Transform, p::RigidBody, p::Collider>();
        w.get<Transform>(b)->position = {0.98f, 0.55f, 0};
        w.get<p::Collider>(b)->shape = p::ShapeKind::Sphere;
        w.get<p::Collider>(b)->size = {0.1f, 0.1f, 0.1f};
        return b;
    };
    const auto steps = [](e::World& w, int n) { for (int i = 0; i < n; ++i) p::step(w, 1.0f / 60); };
    const auto drift = [](e::World& w, e::Entity b) {
        const p::Vec3 at = w.get_read<Transform>(b)->position;
        const float dx = at.x - 0.98f, dy = at.y - 0.55f;
        return std::sqrt(dx * dx + dy * dy);
    };
    for (const p::MotionType motion : {p::MotionType::Kinematic, p::MotionType::Dynamic})
        for (const bool hull : {false, true}) {
            e::World w;
            (void)slab(w, hull, motion);
            const e::Entity b = ball(w);
            steps(w, 120);
            std::printf("%s %s: sphere 2 cm inside edge moved %.5f m in 2 s\n", motion == p::MotionType::Kinematic ? "kinematic" : "dynamic", hull ? "hull" : "box", static_cast<double>(drift(w, b)));
            JAGE_CHECK(drift(w, b) > 0.01f);
            p::release(w);
        }
    e::World w;
    const e::Entity s = slab(w, false, p::MotionType::Static);
    const e::Entity b = ball(w);
    steps(w, 60);
    const float on_static = drift(w, b);
    w.get<p::RigidBody>(s)->motion = p::MotionType::Kinematic;
    steps(w, 120);
    const float on_kinematic = drift(w, b);
    w.get<p::RigidBody>(s)->motion = p::MotionType::Static;
    w.get<Transform>(b)->position = {0.98f, 0.55f, 0};
    w.get<p::RigidBody>(b)->linear_velocity = {0, 0, 0};
    w.get<p::RigidBody>(b)->angular_velocity = {0, 0, 0};
    steps(w, 120);
    const float static_again = drift(w, b);
    std::printf("one box static / kinematic / static again: moved %.5f / %.5f / %.5f m\n", static_cast<double>(on_static), static_cast<double>(on_kinematic), static_cast<double>(static_again));
    JAGE_CHECK(on_static < 1e-3f && on_kinematic > 0.01f && static_again < 1e-3f);
    p::release(w);
}

JAGE_TEST(bodies, world_position_and_transform_only_bodies_collide_across_flat_origin_shift_at_700_km) {
    p::link_physics_components();
    const auto run = [](bool shift_origin) {
        e::World w;
        const e::Entity orig = w.create<jage::scene::SceneOrigin>();
        auto* so = w.get<jage::scene::SceneOrigin>(orig);
        so->space = jage::scene::WorldSpace::Flat;
        so->ecef = {700000.0, 0.0, 400000.0};

        // Static wall behind the ship (Transform-only, 4 m behind the ship along -z)
        const e::Entity wall = box(w, {0.0f, 2.0f, -4.0f}, {20.0f, 10.0f, 1.0f}, false);
        // Dynamic ship carrying WorldPosition at (700000, 0.5, 400000) moving along +x at 4 m/s
        const e::Entity ship = box(w, {0.0f, 0.5f, 0.0f}, {2.0f, 1.0f, 2.0f}, true, 100.0f);
        (void)w.add(ship, e::type_id<jage::scene::WorldPosition>());
        w.get<jage::scene::WorldPosition>(ship)->ecef = {700000.0, 0.5, 400000.0};
        w.get<p::RigidBody>(ship)->gravity_scale = 0.0f;
        w.get<p::RigidBody>(ship)->linear_velocity = {4.0f, 0.0f, 0.0f};
        w.get<p::RigidBody>(ship)->allow_sleep = false;
        // Dynamic Transform-only buoy 3.5 m east of the ship (local +3.5, world 700003.5)
        const e::Entity buoy = box(w, {3.5f, 0.5f, 0.0f}, {1.0f, 1.0f, 1.0f}, true, 20.0f);
        w.get<p::RigidBody>(buoy)->gravity_scale = 0.0f;
        w.get<p::RigidBody>(buoy)->allow_sleep = false;
        // FollowCamera trailing the ship with radius 0.3 m so the wall at z = -4 pulls it in
        const e::Entity cam = w.create<Transform, p::FollowCamera>();
        auto* fc = w.get<p::FollowCamera>(cam);
        fc->target = {ship.id()};
        fc->distance = 9.0f;
        fc->height = 2.0f;
        fc->position_lag = 0.0f;
        fc->heading_lag = 0.0f;

        p::sync(w);
        bool collided_before_or_after = false;
        for (int s = 0; s < 40; ++s) {
            if (shift_origin && s == 10) {
                // Shift origin 1,000 m east and rewrite root Transforms as geo-origin does
                so->ecef.x += 1000.0;
                for (const e::Entity e : {wall, ship, buoy, cam}) w.get<Transform>(e)->position.x -= 1000.0f;
                p::sync(w);
                // Transform-only static wall and dynamic buoy keep their world poses without spurious re-placement
                const p::BodyStateWorld wall_st = p::body_state_world(w, wall);
                JAGE_CHECK(std::fabs(wall_st.position.x - 700000.0) < 1e-4 && std::fabs(wall_st.position.z - 399996.0) < 1e-4);
            }
            p::step(w, 1.0f / 30.0f);
            JAGE_CHECK(p::follow_step(w, cam, 1.0f / 30.0f));
            for (const p::ContactEventWorld& ev : p::take_events_world(w)) {
                if (ev.kind == p::ContactEvent::Kind::CollisionEnter &&
                    ((ev.a == ship && ev.b == buoy) || (ev.a == buoy && ev.b == ship))) {
                    JAGE_CHECK(std::fabs(ev.point.x - 700000.0) < 20.0 && std::fabs(ev.point.z - 400000.0) < 5.0);
                    collided_before_or_after = true;
                }
            }
        }
        const p::BodyStateWorld ship_st = p::body_state_world(w, ship);
        const p::BodyStateWorld buoy_st = p::body_state_world(w, buoy);
        const Transform cam_tr = *w.get_read<Transform>(cam);
        const double cam_world_z = so->ecef.z + static_cast<double>(cam_tr.position.z);
        // Wall front face is at world z = 399996.5; FollowCamera must stay in front of it (z > 399996.0)
        JAGE_CHECK(cam_world_z > 399996.0);
        JAGE_CHECK(collided_before_or_after);
        JAGE_CHECK(buoy_st.linear_velocity.x > 1.0f && ship_st.linear_velocity.x < 4.0f);
        p::release(w);
        return std::pair{ship_st.position, buoy_st.position};
    };
    const auto a = run(false), b = run(true);
    JAGE_CHECK(std::fabs(a.first.x - b.first.x) < 1e-4 && std::fabs(a.second.x - b.second.x) < 1e-4);

    // WorldPosition-only bodies are bit-identical across different SceneOrigin shift schedules (origin-independent).
    const auto run_wp_only = [](double origin_x) {
        e::World w;
        const e::Entity orig = w.create<jage::scene::SceneOrigin>();
        w.get<jage::scene::SceneOrigin>(orig)->space = jage::scene::WorldSpace::Flat;
        w.get<jage::scene::SceneOrigin>(orig)->ecef = {origin_x, 0.0, 400000.0};
        const e::Entity a = box(w, {0, 0, 0}, {2, 2, 2}, true, 50.0f);
        (void)w.add(a, e::type_id<jage::scene::WorldPosition>());
        w.get<jage::scene::WorldPosition>(a)->ecef = {700000.0, 1.0, 400000.0};
        w.get<p::RigidBody>(a)->gravity_scale = 0.0f;
        w.get<p::RigidBody>(a)->linear_velocity = {3.0f, 0.0f, 0.0f};
        const e::Entity b = box(w, {0, 0, 0}, {2, 2, 2}, true, 50.0f);
        (void)w.add(b, e::type_id<jage::scene::WorldPosition>());
        w.get<jage::scene::WorldPosition>(b)->ecef = {700003.0, 1.0, 400000.0};
        w.get<p::RigidBody>(b)->gravity_scale = 0.0f;
        for (int s = 0; s < 30; ++s) {
            if (s == 15) w.get<jage::scene::SceneOrigin>(orig)->ecef.x += 500.0;
            p::step(w, 1.0f / 30.0f);
        }
        const std::uint64_t h = p::state_hash(w);
        p::release(w);
        return h;
    };
    JAGE_CHECK(run_wp_only(700000.0) == run_wp_only(699000.0));
}

namespace {
// A world with an origin, and that origin moved with every root that has no WorldPosition mapped as geo-origin maps it.
struct OriginWorld {
    e::World w;
    e::Entity origin{};
    jage::scene::WorldSpace space;
    explicit OriginWorld(jage::scene::WorldSpace s) : space(s) {
        origin = w.create<jage::scene::SceneOrigin>();
        jage::scene::SceneOrigin& so = *w.get<jage::scene::SceneOrigin>(origin);
        so.space = s;
        so.ecef = s == jage::scene::WorldSpace::Flat ? jage::schema::Vec3d{700000.3, 0, 400000.7} : jage::schema::Vec3d{6378137.0, 0, 0};
    }
    ~OriginWorld() { p::release(w); }
    void shift(double way) {
        jage::scene::OriginWatch watch(w);
        (void)watch.moved();
        // along the ground of either space
        w.get<jage::scene::SceneOrigin>(origin)->ecef.y += space == jage::scene::WorldSpace::Geodetic ? way : 0;
        w.get<jage::scene::SceneOrigin>(origin)->ecef.x += space == jage::scene::WorldSpace::Flat ? way : 0;
        JAGE_CHECK(watch.moved());
        e::Query loose(w, e::QueryDesc{{e::type_id<Transform>()}, {e::type_id<jage::scene::WorldPosition>(), e::type_id<e::Parent>()}, {}, {}, true});
        for (e::ChunkView& v : loose.chunks())
            for (Transform& t : v.get<Transform>()) { t.position = watch.map(t.position); t.rotation = watch.map_rotation(t.rotation); }
        jage::scene::sync_world_transforms(w);
    }
    e::Entity crate(p::Vec3 at, bool world_position) {
        const e::Entity c = box(w, at, {1, 1, 1}, true, 10);
        if (!world_position) return c;
        w.add(c, e::type_id<jage::scene::WorldPosition>());
        JAGE_CHECK(jage::scene::place_root_local(w, c, at, {}));
        return c;
    }
};
double apart(const p::Vec3d& a, const p::Vec3d& b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)); }
bool rest(e::World& w, e::Entity x) {
    for (int i = 0; i < 300 && !p::body_state(w, x).sleeping; ++i) p::step(w, 1.0f / 60);
    return p::body_state(w, x).sleeping;
}
}  // namespace

// The floor was placed again one step after every shift by more than a rounding, which woke all that slept on it
JAGE_TEST(bodies, a_crate_asleep_on_a_loose_floor_sleeps_through_uneven_origin_shifts) {
    for (const auto space : {jage::scene::WorldSpace::Flat, jage::scene::WorldSpace::Geodetic}) {
        OriginWorld o(space);
        const e::Entity floor = box(o.w, {3.3f, -0.5f, -2.7f}, {20, 1, 20}, false);
        const e::Entity crate = o.crate({3.3f, 0.5f, -2.7f}, false);
        JAGE_CHECK(rest(o.w, crate));
        const p::Vec3d stood = p::body_state_world(o.w, floor).position;
        std::size_t awake = 0;
        for (const double way : {777.77, -1000.1, 333.33, 5000.05}) {
            o.shift(way);
            for (int s = 0; s < 3; ++s) {
                p::step(o.w, 1.0f / 60);
                awake += p::body_state(o.w, crate).sleeping ? 0u : 1u;
            }
        }
        const p::BodyStateWorld now = p::body_state_world(o.w, floor);
        const p::Vec3d named = jage::scene::to_world(o.w, o.w.get_read<Transform>(floor)->position);
        std::printf("    %s: awake in %zu of 12 steps after a shift, the floor %.9f m from where it stood, its Transform %.6f m\n", std::string(jage::scene::world_space_name(space)).c_str(), awake, apart(now.position, stood), apart(named, stood));
        JAGE_CHECK(awake == 0 && apart(now.position, stood) == 0 && apart(named, stood) < 1e-3);
    }
}

// The same floor of the plane: its place is mapped in doubles and its Transform's rounded, which read as moved bit for bit
JAGE_TEST(bodies, a_planar_crate_sleeps_through_uneven_origin_shifts_and_a_queued_push_keeps_its_point) {
    for (const auto space : {jage::scene::WorldSpace::Flat, jage::scene::WorldSpace::Geodetic}) {
        OriginWorld o(space);
        const e::Entity floor = box(o.w, {3.3f, -0.5f, 0}, {20, 1, 1}, false);
        const e::Entity crate = o.crate({3.3f, 0.5f, 0}, false);
        const e::Entity puck = box(o.w, {30.7f, 40.3f, 0}, {1, 1, 1}, true, 10);
        for (const e::Entity x : {floor, crate, puck}) o.w.add(x, e::type_id<p::Body2D>());
        o.w.get<p::RigidBody>(puck)->gravity_scale = 0;
        JAGE_CHECK(rest(o.w, crate));
        std::size_t awake = 0;
        for (const double way : {777.77, -1000.1, 333.33, 1500.05}) {
            o.shift(way);
            for (int s = 0; s < 3; ++s) {
                p::step(o.w, 1.0f / 60);
                awake += p::body_state(o.w, crate).sleeping ? 0u : 1u;
            }
        }
        p::add_force_at(o.w, puck, {0, 100, 0}, p::body_state(o.w, puck).position, p::ForceMode::Impulse);
        o.shift(777.77);
        steps(o.w, 1);
        const p::BodyState pushed = p::body_state(o.w, puck);
        std::printf("    %s: awake in %zu of 12 steps after a shift; the push gives %.3f m/s and %.3f rad/s\n", std::string(jage::scene::world_space_name(space)).c_str(), awake, static_cast<double>(pushed.linear_velocity.y), static_cast<double>(pushed.angular_velocity.z));
        JAGE_CHECK(awake == 0 && near(pushed.linear_velocity.y, 10, 0.05f) && std::fabs(pushed.angular_velocity.z) < 0.05f);
    }
}

// Bug: the move wrote the body's rotation over the Transform's, and the body of a sheared shape holds none of the entity's
JAGE_TEST(bodies, a_ramp_with_a_sheared_collider_keeps_its_slope_through_an_origin_shift) {
    for (const auto space : {jage::scene::WorldSpace::Flat, jage::scene::WorldSpace::Geodetic})
        for (const bool child : {false, true}) {
            OriginWorld o(space);
            const e::Entity ramp = box(o.w, {3.3f, 0, -2.7f}, {1, 1, 1}, false);
            Transform& t = *o.w.get<Transform>(ramp);
            t.scale = {4, 1, 1};
            t.rotation = {0, 0, 0.25881905f, 0.96592583f};
            o.w.get<p::Collider>(ramp)->rotation = {0, 0, 0.17364818f, 0.98480775f};
            if (child) {
                const e::Entity yard = o.w.create<Transform>();
                o.w.get<Transform>(yard)->position = {3.3f, 0, -2.7f};
                o.w.get<Transform>(ramp)->position = {};
                JAGE_CHECK(e::set_parent(o.w, ramp, yard));
            }
            steps(o.w, 2);
            const p::Vec3d above = jage::scene::to_world(o.w, p::Vec3{4.1f, 6, -2.7f}), fall = jage::scene::to_world_direction(o.w, {0, -1, 0});
            const p::Vec3 down{static_cast<float>(fall.x), static_cast<float>(fall.y), static_cast<float>(fall.z)};
            p::HitWorld before, after;
            JAGE_CHECK(p::raycast_world(o.w, above, down, 20, before));
            o.shift(40000.25);
            const jage::schema::Quat mapped = o.w.get_read<Transform>(ramp)->rotation;
            steps(o.w, 3);
            const jage::schema::Quat kept = o.w.get_read<Transform>(ramp)->rotation;
            JAGE_CHECK(p::raycast_world(o.w, above, down, 20, after));
            const auto across = [](float a, float b) { return static_cast<double>(a) - static_cast<double>(b); };
            const double turned = std::hypot(across(after.normal.x, before.normal.x), across(after.normal.y, before.normal.y), across(after.normal.z, before.normal.z));
            std::printf("    %s%s: the ramp %.6f m on under the ray, its slope %.6f rad\n", std::string(jage::scene::world_space_name(space)).c_str(), child ? ", a child" : "", after.distance - before.distance, turned);
            JAGE_CHECK(std::memcmp(&mapped, &kept, sizeof kept) == 0 && std::fabs(after.distance - before.distance) < 0.01 && turned < 1e-3);
        }
}

// A body with a WorldPosition read as moved after every step it was written in, so it never came to rest
JAGE_TEST(bodies, a_crate_with_a_world_position_falls_asleep_in_every_space) {
    for (const auto space : {jage::scene::WorldSpace::Flat, jage::scene::WorldSpace::Geodetic}) {
        OriginWorld o(space);
        (void)box(o.w, {3.3f, -0.5f, -2.7f}, {20, 1, 20}, false);
        const e::Entity crate = o.crate({3.3f, 0.6f, -2.7f}, true);
        JAGE_CHECK(rest(o.w, crate));
        o.shift(777.77);
        steps(o.w, 3);
        JAGE_CHECK(p::body_state(o.w, crate).sleeping);
    }
    e::World w;  // a server's Flat world: no origin
    jage::scene::set_world_space(w, jage::scene::WorldSpace::Flat);
    (void)box(w, {3.3f, -0.5f, -2.7f}, {20, 1, 20}, false);
    const e::Entity crate = box(w, {3.3f, 0.6f, -2.7f}, {1, 1, 1}, true, 10);
    w.add(crate, e::type_id<jage::scene::WorldPosition>());
    JAGE_CHECK(jage::scene::place_root_local(w, crate, {3.3f, 0.6f, -2.7f}, {}) && rest(w, crate));
    p::release(w);
}

JAGE_TEST(bodies, a_lift_that_stops_in_the_step_of_an_origin_shift_stands_there) {
    for (const auto space : {jage::scene::WorldSpace::Flat, jage::scene::WorldSpace::Geodetic}) {
        OriginWorld o(space);
        const e::Entity lift = box(o.w, {1.7f, 0, 0}, {2, 0.2f, 2}, true);
        o.w.get<p::RigidBody>(lift)->motion = p::MotionType::Kinematic;
        steps(o.w, 1);
        for (int s = 0; s < 10; ++s) {
            o.w.get<Transform>(lift)->position.y += 0.1f;
            steps(o.w, 1);
        }
        const p::BodyStateWorld moving = p::body_state_world(o.w, lift);
        const auto doubles = [](p::Vec3 v) { return p::Vec3d{static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; };
        const p::Vec3d before_shift = doubles(moving.linear_velocity);
        o.shift(777.77);
        steps(o.w, 1);
        const p::BodyStateWorld after = p::body_state_world(o.w, lift);
        std::printf("    %s: %.6f m on after it stopped in the shift's step\n", std::string(jage::scene::world_space_name(space)).c_str(), apart(after.position, moving.position));
        const float climbing = jage::scene::to_local_direction(o.w, before_shift).y, stopped = jage::scene::to_local_direction(o.w, doubles(after.linear_velocity)).y;
        JAGE_CHECK(climbing > 5 && apart(after.position, moving.position) < 1e-3 && std::fabs(stopped) < 0.01f);
    }
}

// The origin is looked up once and kept: no step and no query goes over the world's archetypes again until it has another one
JAGE_TEST(bodies, steps_and_queries_search_for_no_origin_again) {
    for (const bool has : {false, true}) {
        e::World w;
        if (has) w.get<jage::scene::SceneOrigin>(w.create<jage::scene::SceneOrigin>())->space = jage::scene::WorldSpace::Flat;
        (void)box(w, {0, -0.5f, 0}, {40, 1, 40}, false);
        std::vector<e::Entity> crates;
        for (int i = 0; i < 32; ++i) crates.push_back(box(w, {static_cast<float>(i % 8) * 2 - 8, 0.5f, static_cast<float>(i / 8) * 2 - 4}, {1, 1, 1}, true, 10));
        steps(w, 3);
        for (const e::Entity c : crates) (void)p::body_state(w, c);
        const std::uint64_t before = jage::scene::origin_searches();
        for (int s = 0; s < 10; ++s) {
            steps(w, 1);
            for (const e::Entity c : crates) (void)p::body_state(w, c);
        }
        const std::uint64_t settled = jage::scene::origin_searches() - before;
        (void)w.create<Transform, p::PhysicsSettings, p::Collider, jage::scene::LocalToWorld>();
        for (const e::Entity c : crates) (void)p::body_state(w, c);
        const std::uint64_t grown = jage::scene::origin_searches() - before - settled;
        std::printf("    %s an origin: %llu searches in 10 steps and 320 queries, %llu after a new archetype\n", has ? "with" : "without", static_cast<unsigned long long>(settled), static_cast<unsigned long long>(grown));
        JAGE_CHECK(settled == 0 && grown <= 2u);
        p::release(w);
    }
}
