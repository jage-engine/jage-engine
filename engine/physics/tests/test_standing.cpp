// What a sync plans (manual 35, "Standing colliders"): the cost of standing colliders, and every change of one against a world that plans every body.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/snapshot.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/test/test.hpp"

namespace p = jage::physics;
namespace e = jage::ecs;
namespace c = jage::csg;
namespace jage::physics::detail {  // bodies.hpp
void plan_every_body(ecs::World& world, bool every);
std::uint32_t planned_bodies(ecs::World& world);
}  // namespace jage::physics::detail

using jage::scene::AffineTransform;
using jage::scene::SceneOrigin;
using jage::scene::Transform;
using jage::scene::WorldPosition;

namespace {

constexpr float kStep = 1.0f / 60.0f;
constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
constexpr std::uint64_t kSlab = 0x5A01, kRock = 0x5A02, kField = 0x5B00, kIce = 0x5A11, kMud = 0x5A12;

e::Entity place(e::World& w, e::Entity x, p::Vec3 at) { w.get<Transform>(x)->position = at; return x; }

e::Entity box(e::World& w, p::Vec3 at, p::Vec3 size) {
    const e::Entity x = place(w, w.create<Transform, p::Collider>(), at);
    w.get<p::Collider>(x)->size = size;
    return x;
}

e::Entity mover(e::World& w, p::Vec3 at, p::MotionType motion) {
    const e::Entity x = place(w, w.create<Transform, p::Collider, p::RigidBody>(), at);
    w.get<p::Collider>(x)->size = {0.5f, 0.5f, 0.5f};
    w.get<p::RigidBody>(x)->motion = motion;
    w.get<p::RigidBody>(x)->allow_sleep = false;
    return x;
}

void link_components() {
    p::link_physics_components();
    c::link_csg_components();
}

// A standing field of meshes, boxes and some triggers, one in three below a parent, with the movers over a floor beside it.
void field(e::World& w, int standing, int moving) {
    link_components();
    for (std::uint64_t m = 0; m < 8; ++m) {
        const float top = 0.3f + static_cast<float>(m) * 0.1f;
        const std::vector<p::Vec3> points{{0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}, {0.5f, top, 0.5f}};
        const std::vector<std::uint32_t> indices{0, 1, 2, 0, 2, 3, 0, 4, 1, 1, 4, 2, 2, 4, 3, 3, 4, 0};
        p::bind_mesh(kField + m, points, indices);
    }
    const e::Entity root = place(w, w.create<Transform>(), {0, 0, 60});
    for (int i = 0; i < standing; ++i) {
        const e::Entity x = box(w, {static_cast<float>(i % 80) * 1.5f, 0.5f, static_cast<float>(i / 80) * 1.5f}, {1, 1, 1});
        p::Collider& k = *w.get<p::Collider>(x);
        k.trigger = i % 31 == 0;
        if (i % 31 > 9) { k.shape = p::ShapeKind::Mesh; k.mesh.id = kField + static_cast<std::uint64_t>(i % 8); }
        if (i % 3 == 0) JAGE_CHECK(e::set_parent(w, x, root));
    }
    (void)box(w, {0, -0.5f, -50}, {80, 1, 80});
    for (int i = 0; i < moving; ++i) (void)mover(w, {static_cast<float>(i % 10) * 1.5f, 1 + static_cast<float>(i / 10) * 0.8f, -50}, p::MotionType::Dynamic);
}

// What the script changes, the same entities in both worlds.
struct Scene {
    e::World w;
    e::Entity floor, a, b, last, root, group, grouped, body, left, right, sheared, lean, turned, heights, slab, rock, carved, combine, brush, trigger, upper, under, settings, origin, flat, far;

    Scene() {
        link_components();
        floor = box(w, {0, -0.5f, 0}, {60, 1, 60});
        a = box(w, {-8, 0.5f, 0}, {1, 1, 1});
        b = box(w, {-6, 0.5f, 0}, {1, 1, 1});
        root = place(w, w.create<Transform>(), {0, 0, 4});
        group = place(w, w.create<Transform>(), {-8, 0, 0});
        grouped = box(w, {0, 0.5f, 0}, {1, 1, 1});
        body = place(w, w.create<Transform, p::RigidBody>(), {3, 0, 0});
        w.get<p::RigidBody>(body)->motion = p::MotionType::Static;
        left = box(w, {0, 0.5f, 0}, {1, 1, 1});
        right = box(w, {1, 0.5f, 0}, {1, 1, 1});
        JAGE_CHECK(e::set_parent(w, group, root) && e::set_parent(w, grouped, group) && e::set_parent(w, body, group) && e::set_parent(w, left, body) && e::set_parent(w, right, body));
        lean = place(w, w.create<Transform>(), {-2, 0.5f, 4});
        w.get<Transform>(lean)->scale = {2, 1, 1};
        sheared = box(w, {}, {1, 1, 1});
        w.get<Transform>(sheared)->rotation = {0, 0, 0.38268343f, 0.92387953f};
        JAGE_CHECK(e::set_parent(w, sheared, lean));
        turned = box(w, {2, 0.5f, 4}, {1, 1, 1});
        heights = place(w, w.create<Transform, p::Collider>(), {8, 0.2f, 8});
        w.get<p::Collider>(heights)->shape = p::ShapeKind::Heightfield;
        p::set_shape_data(w, heights, hill(0.3f));
        slab = place(w, w.create<Transform, p::Collider>(), {8, 0.5f, 0});
        w.get<p::Collider>(slab)->shape = p::ShapeKind::Mesh;
        w.get<p::Collider>(slab)->mesh.id = kSlab;
        rock = place(w, w.create<Transform, p::Collider>(), {11, 0.5f, 0});
        w.get<p::Collider>(rock)->shape = p::ShapeKind::Convex;
        w.get<p::Collider>(rock)->mesh.id = kRock;
        carved = place(w, w.create<Transform, c::CsgBody, p::Collider>(), {-8, 0.5f, 8});
        w.get<c::CsgBody>(carved)->source = {c::CsgShapeKind::Box, {2, 1, 2}, 24, {}};
        w.get<p::Collider>(carved)->shape = p::ShapeKind::Csg;
        combine = place(w, w.create<Transform, c::CsgCombine, p::Collider>(), {-4, 0.5f, 8});
        w.get<c::CsgCombine>(combine)->collider = c::CsgCollider::Exact;
        w.get<p::Collider>(combine)->shape = p::ShapeKind::Csg;
        brush = w.create<Transform, c::CsgBrush>();
        w.get<c::CsgBrush>(brush)->size = {2, 1, 2};
        JAGE_CHECK(e::set_parent(w, brush, combine));
        trigger = box(w, {0, 1, 8}, {1, 2, 1});
        w.get<p::Collider>(trigger)->trigger = true;
        flat = box(w, {14, 0.5f, 0}, {2, 1, 1});
        far = box(w, {14, 0.5f, 4}, {1, 1, 1});
        upper = box(w, {12, 0.5f, 5}, {1, 1, 1});
        under = box(w, {0, 1, 0}, {0.5f, 1, 0.5f});
        JAGE_CHECK(e::set_parent(w, under, upper));
        last = box(w, {-10, 0.5f, 0}, {1, 1, 1});
        settings = w.create<p::PhysicsSettings>();
        origin = e::kNullEntity;
        for (int i = 0; i < 12; ++i) (void)mover(w, {static_cast<float>(i) * 2 - 11, 2.5f, static_cast<float>(i % 3) * 4}, p::MotionType::Dynamic);
        (void)mover(w, {0, 5, 0}, p::MotionType::Kinematic);
    }
    static p::ShapeData hill(float top) {
        p::ShapeData d;
        d.samples = 5;
        d.spacing = 1;
        d.heights.assign(25, 0.0f);
        d.heights[12] = top;
        return d;
    }
    void results() {
        c::update(w, true);
        (void)c::update_combines(w, true);
    }
};

struct Change {
    const char* what;
    std::function<void(Scene&)> make;
    bool plans = true;  // a body is planned for it: not for one that only goes
};

void surface(std::uint64_t id, float friction, float restitution) {
    p::MaterialValues v;
    v.friction = friction;
    v.restitution = restitution;
    p::bind_material(id, v);
}
void slab_mesh(float top) {
    const std::vector<p::Vec3> points{{-1, top, -1}, {1, top, -1}, {1, top, 1}, {-1, top, 1}};
    const std::vector<std::uint32_t> indices{0, 2, 1, 0, 3, 2};
    p::bind_mesh(kSlab, points, indices);
}
void rock_mesh(float size) {
    const std::vector<p::Vec3> points{{0, 0, 0}, {size, 0, 0}, {0, size, 0}, {0, 0, size}};
    const std::vector<std::uint32_t> indices{0, 2, 1, 0, 1, 3, 0, 3, 2, 1, 2, 3};
    p::bind_mesh(kRock, points, indices);
}

std::vector<std::uint8_t> section(e::World& w) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(e::capture(w, bytes, error));
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return {};
    const std::span<const std::uint8_t> s = snap->section(p::kSnapshotSection);
    return {s.begin(), s.end()};
}

// The bodies as the snapshot has them, and what a ray finds on them: the collider, its place and its material.
bool same(Scene& skips, Scene& plans) {
    if (p::state_hash(skips.w) != p::state_hash(plans.w) || section(skips.w) != section(plans.w)) return false;
    p::QueryFilter filter;
    filter.triggers = true;
    for (int x = -12; x <= 16; ++x)
        for (int z = -1; z <= 9; ++z) {
            p::Hit one, two;
            const p::Vec3 from{static_cast<float>(x) + 0.1f, 9, static_cast<float>(z) + 0.1f};
            const bool hit = p::raycast(skips.w, from, {0, -1, 0}, 20, one, filter);
            if (hit != p::raycast(plans.w, from, {0, -1, 0}, 20, two, filter)) return false;
            if (!hit) continue;
            if (one.entity != two.entity || one.body != two.body || std::memcmp(&one.distance, &two.distance, sizeof(float)) != 0) return false;
            if (p::material_of(skips.w, one).material != p::material_of(plans.w, two).material) return false;
        }
    return true;
}

std::vector<Change> changes() {
    const auto collider = [](e::Entity Scene::* of, auto edit) { return [of, edit](Scene& s) { edit(*s.w.get<p::Collider>(s.*of)); }; };
    const auto transform = [](e::Entity Scene::* of, auto edit) { return [of, edit](Scene& s) { edit(*s.w.get<Transform>(s.*of)); }; };
    std::vector<Change> all{
        {"a collider's size", collider(&Scene::a, [](p::Collider& k) { k.size = {1, 1.5f, 1}; })},
        {"its centre and rotation", collider(&Scene::a, [](p::Collider& k) { k.center = {0.2f, 0, 0}; k.rotation = {0, 0.38268343f, 0, 0.92387953f}; })},
        {"its shape", collider(&Scene::a, [](p::Collider& k) { k.shape = p::ShapeKind::Sphere; })},
        {"its density", collider(&Scene::a, [](p::Collider& k) { k.density = 400; })},
        {"its layer and mask", collider(&Scene::a, [](p::Collider& k) { k.layer = 3; k.collides_with = 0x00FF; })},
        {"its trigger", collider(&Scene::a, [](p::Collider& k) { k.trigger = true; })},
        {"its material", collider(&Scene::b, [](p::Collider& k) { k.material.id = kIce; })},
        {"its material back and another one's", [](Scene& s) { s.w.get<p::Collider>(s.b)->material.id = 0; s.w.get<p::Collider>(s.floor)->material.id = kMud; }},
        {"a collider of a static RigidBody", collider(&Scene::left, [](p::Collider& k) { k.size = {1, 2, 1}; })},
        {"a collider's Transform", transform(&Scene::a, [](Transform& t) { t.position.x += 0.5f; })},
        {"its rotation and scale", transform(&Scene::a, [](Transform& t) { t.rotation = {0, 0.38268343f, 0, 0.92387953f}; t.scale = {2, 1, 2}; })},
        {"a place that is no number", transform(&Scene::a, [](Transform& t) { t.position.x = kNan; })},
        {"a place again", transform(&Scene::a, [](Transform& t) { t.position.x = -7; })},
        {"a parent that is no number", transform(&Scene::group, [](Transform& t) { t.scale.y = kNan; })},
        {"the parent again", transform(&Scene::group, [](Transform& t) { t.scale.y = 1; })},
        {"a collider below its body", transform(&Scene::right, [](Transform& t) { t.position.z = 0.5f; })},
        {"the static body's Transform", transform(&Scene::body, [](Transform& t) { t.position.y = 0.25f; })},
        {"the parent of a body and of a collider", transform(&Scene::group, [](Transform& t) { t.position.x -= 0.5f; })},
        {"the parent's parent", transform(&Scene::root, [](Transform& t) { t.position.y = 0.1f; })},
        {"a scale above", transform(&Scene::root, [](Transform& t) { t.scale = {1.5f, 1.5f, 1.5f}; })},
        {"what leans a static shape", transform(&Scene::lean, [](Transform& t) { t.scale = {1, 2, 1}; })},
        {"an AffineTransform", [](Scene& s) { s.w.add(s.turned, e::type_id<AffineTransform>()); double* m = s.w.get<AffineTransform>(s.turned)->matrix; m[3] = 0.5; m[9] = 2; m[10] = 0.5; m[11] = 4; }},
        {"its matrix", [](Scene& s) { s.w.get<AffineTransform>(s.turned)->matrix[3] = 0.2; }},
        {"no AffineTransform", [](Scene& s) { s.w.remove(s.turned, e::type_id<AffineTransform>()); }},
        {"an AffineTransform above", [](Scene& s) { s.w.add(s.group, e::type_id<AffineTransform>()); double* m = s.w.get<AffineTransform>(s.group)->matrix; m[3] = 0.3; m[9] = -8; }},
        {"no AffineTransform above", [](Scene& s) { s.w.remove(s.group, e::type_id<AffineTransform>()); }},
        {"a new parent", [](Scene& s) { JAGE_CHECK(e::set_parent(s.w, s.b, s.root)); }},
        {"another parent", [](Scene& s) { JAGE_CHECK(e::set_parent(s.w, s.b, s.lean)); }},
        {"no parent", [](Scene& s) { JAGE_CHECK(e::detach(s.w, s.b)); }},
        {"a parent with another parent", [](Scene& s) { JAGE_CHECK(e::set_parent(s.w, s.group, s.lean)); }},
        {"the parent back", [](Scene& s) { JAGE_CHECK(e::set_parent(s.w, s.group, s.root)); }},
        {"a collider of another body", [](Scene& s) { JAGE_CHECK(e::set_parent(s.w, s.grouped, s.body)); }},
        {"and back", [](Scene& s) { JAGE_CHECK(e::set_parent(s.w, s.grouped, s.group)); }},
        {"a disabled collider", [](Scene& s) { s.w.set_enabled(s.a, false); }, false},
        {"an enabled one", [](Scene& s) { s.w.set_enabled(s.a, true); }},
        {"a disabled body", [](Scene& s) { s.w.set_enabled(s.body, false); }, false},
        {"an enabled body", [](Scene& s) { s.w.set_enabled(s.body, true); }},
        {"one disabled collider of two", [](Scene& s) { s.w.set_enabled(s.right, false); }},
        {"both", [](Scene& s) { s.w.set_enabled(s.right, true); }},
        {"a disabled collider above another one", [](Scene& s) { s.w.set_enabled(s.upper, false); }, false},
        {"it enabled again", [](Scene& s) { s.w.set_enabled(s.upper, true); }},
        {"no Collider above another one", [](Scene& s) { s.w.remove(s.upper, e::type_id<p::Collider>()); }, false},
        {"a Collider there again", [](Scene& s) { s.w.add(s.upper, e::type_id<p::Collider>()); s.w.get<p::Collider>(s.upper)->size = {1, 1, 1}; }},
        {"a static body's mass and centre", [](Scene& s) { s.w.get<p::RigidBody>(s.body)->mass = 20; s.w.get<p::RigidBody>(s.body)->center_of_mass = {0, 0.5f, 0}; }},
        {"a RigidBody above a collider", [](Scene& s) { s.w.add(s.group, e::type_id<p::RigidBody>()); s.w.get<p::RigidBody>(s.group)->motion = p::MotionType::Static; }},
        {"no RigidBody above", [](Scene& s) { s.w.remove(s.group, e::type_id<p::RigidBody>()); }},
        {"a static body that moves", [](Scene& s) { s.w.get<p::RigidBody>(s.body)->motion = p::MotionType::Kinematic; }},
        {"and stands again", [](Scene& s) { s.w.get<p::RigidBody>(s.body)->motion = p::MotionType::Static; }},
        {"a height field's heights", [](Scene& s) { p::set_shape_data(s.w, s.heights, Scene::hill(0.8f)); }},
        {"none", [](Scene& s) { p::clear_shape_data(s.w, s.heights); }},
        {"heights again", [](Scene& s) { p::set_shape_data(s.w, s.heights, Scene::hill(0.5f)); }},
        {"points instead of a mesh", [](Scene& s) { p::ShapeData d; d.points = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}}; p::set_shape_data(s.w, s.rock, std::move(d)); }},
        {"the mesh again", [](Scene& s) { p::clear_shape_data(s.w, s.rock); }},
        {"a carved body", [](Scene& s) { (void)c::carve(s.w, s.carved, c::CsgOp::Subtract, {c::CsgShapeKind::Box, {1, 2, 1}, 24, {}}, c::Mat4d::translation({-8, 0.5, 8})); }},
        {"a carved body's mass", [](Scene& s) { s.w.get<c::CsgBody>(s.carved)->mass = 30; }},
        {"a brush", [](Scene& s) { s.w.get<c::CsgBrush>(s.brush)->size = {2, 2, 2}; }},
        {"a combine without a collider", [](Scene& s) { s.w.get<c::CsgCombine>(s.combine)->collider = c::CsgCollider::None; }},
        {"and with one", [](Scene& s) { s.w.get<c::CsgCombine>(s.combine)->collider = c::CsgCollider::Exact; }},
        {"gravity", [](Scene& s) { s.w.get<p::PhysicsSettings>(s.settings)->gravity = {0, -4, 0}; }, false},
        {"a destroyed collider", [](Scene& s) { s.w.destroy(s.a); }, false},
        {"a new one in its row", [](Scene& s) { s.a = box(s.w, {-8, 0.5f, 1}, {1, 2, 1}); }},
        {"no Collider", [](Scene& s) { s.w.remove(s.b, e::type_id<p::Collider>()); }, false},
        {"a Collider", [](Scene& s) { s.w.add(s.b, e::type_id<p::Collider>()); s.w.get<p::Collider>(s.b)->size = {1, 1, 1}; }},
        {"the last row", [](Scene& s) { s.w.destroy(s.last); }, false},
        {"two that change places", [](Scene& s) { std::swap(*s.w.get<Transform>(s.a), *s.w.get<Transform>(s.b)); }},
        {"a pose set for a query and taken back", [](Scene& s) {
             const Transform was = *s.w.get_read<Transform>(s.a);
             s.w.get<Transform>(s.a)->position.y += 1;
             p::pose_bodies(s.w, std::span<const e::Entity>(&s.a, 1));
             *s.w.get<Transform>(s.a) = was;
         }},
        {"a planar body", [](Scene& s) { s.w.add(s.flat, e::type_id<p::Body2D>()); }},
        {"a one-way one", [](Scene& s) { s.w.get<p::Body2D>(s.flat)->one_way = true; }},
        {"neither", [](Scene& s) { s.w.remove(s.flat, e::type_id<p::Body2D>()); }},
        {"a world space", [](Scene& s) { jage::scene::set_world_space(s.w, jage::scene::WorldSpace::Flat); }},
        {"a WorldPosition", [](Scene& s) { s.w.add(s.far, e::type_id<WorldPosition>()); s.w.get<WorldPosition>(s.far)->ecef = {14, 0.5, 5}; }},
        {"its place", [](Scene& s) { s.w.get<WorldPosition>(s.far)->ecef.y = 1; }},
        {"a body held, moved by a sync and put back", [](Scene& s) {
             p::BodyHold held;
             p::hold_bodies(s.w, std::span<const e::Entity>(&s.a, 1), held);
             s.w.get<Transform>(s.a)->position.y += 1;
             p::sync(s.w);
             p::restore_bodies(s.w, held);
         }},
        {"an origin", [](Scene& s) { s.origin = s.w.create<SceneOrigin>(); s.w.get<SceneOrigin>(s.origin)->space = jage::scene::WorldSpace::Flat; }},
        {"an origin that moves", [](Scene& s) { s.w.get<SceneOrigin>(s.origin)->ecef.x += 2; }},
        {"no origin", [](Scene& s) { s.w.destroy(s.origin); }},
        {"a destroyed parent", [](Scene& s) { s.w.destroy(s.root); }},
        {"a destroyed body with its children", [](Scene& s) { e::destroy_subtree(s.w, s.body); }, false},
    };
    return all;
}

void step_both(Scene& skips, Scene& plans) {
    for (Scene* s : {&skips, &plans}) { s->results(); p::step(s->w, kStep); }
}

}  // namespace

// The sync plans the movers alone, however many colliders stand beside them.
JAGE_TEST(standing, a_step_plans_no_more_bodies_with_more_standing_ones) {
    for (const int standing : {0, 1500, 6000}) {
        e::World w;
        field(w, standing, 50);
        p::step(w, kStep);
        JAGE_CHECK(p::detail::planned_bodies(w) == static_cast<std::uint32_t>(standing) + 51);
        for (int i = 0; i < 3; ++i) {
            p::step(w, kStep);
            JAGE_CHECK(p::detail::planned_bodies(w) == 50);
        }
        JAGE_CHECK(p::stats(w).statics == static_cast<std::uint32_t>(standing) + 1);
    }
}

// One standing collider that changes is planned, its neighbours in the chunk are not.
JAGE_TEST(standing, a_write_plans_the_collider_it_changed) {
    e::World w;
    field(w, 300, 5);
    const e::Entity one = box(w, {0, 0.5f, -5}, {1, 1, 1});
    for (int i = 0; i < 2; ++i) p::step(w, kStep);
    JAGE_CHECK(p::detail::planned_bodies(w) == 5);
    w.get<Transform>(one)->position.y = 2;
    p::step(w, kStep);
    JAGE_CHECK(p::detail::planned_bodies(w) == 6);
    *w.get<Transform>(one) = Transform{*w.get_read<Transform>(one)};
    p::step(w, kStep);
    JAGE_CHECK(p::detail::planned_bodies(w) == 5);
}

// Each change takes effect in the step a full walk sees it in, with the same bodies, ids and contacts after it.
JAGE_TEST(standing, every_change_takes_effect_in_the_same_step_as_with_a_full_walk) {
    slab_mesh(0.5f);
    rock_mesh(1);
    surface(kIce, 0.02f, 0);
    surface(kMud, 0.9f, 0.1f);
    const auto skips = std::make_unique<Scene>(), plans = std::make_unique<Scene>();
    p::detail::plan_every_body(plans->w, true);
    for (int i = 0; i < 6; ++i) step_both(*skips, *plans);
    JAGE_CHECK(same(*skips, *plans));
    const std::uint32_t moving = 13;
    JAGE_CHECK(p::detail::planned_bodies(skips->w) == moving);
    const auto check = [&](const char* what, bool plans_one) {
        step_both(*skips, *plans);
        const std::uint32_t planned = p::detail::planned_bodies(skips->w);
        const bool right = same(*skips, *plans) && (!plans_one || planned > moving);
        if (!right) std::printf("    %s: %u bodies planned\n", what, planned);
        JAGE_CHECK(right);
        for (int i = 0; i < 2; ++i) step_both(*skips, *plans);
        if (!same(*skips, *plans)) std::printf("    after %s\n", what);
        JAGE_CHECK(same(*skips, *plans));
    };
    for (const Change& change : changes()) {
        change.make(*skips);
        change.make(*plans);
        check(change.what, change.plans);
    }
    // what every world names
    surface(kMud, 0.1f, 0.5f);
    check("a material's values", true);
    p::unbind_material(kIce);
    surface(kIce, 0.3f, 0);
    check("a material bound again", true);
    slab_mesh(0.8f);
    check("a mesh", true);
    rock_mesh(1.5f);
    check("a convex mesh", true);
    // a snapshot brings back the bodies of its time, and the steps after it go on as in a world that plans every body
    std::vector<std::shared_ptr<const e::Snapshot>> taken;
    for (Scene* s : {skips.get(), plans.get()}) {
        std::vector<std::uint8_t> bytes;
        std::string error;
        JAGE_CHECK(e::capture(s->w, bytes, error));
        taken.push_back(e::Snapshot::open(std::move(bytes), error));
        s->w.get<Transform>(s->b)->position.y += 1;
    }
    surface(kMud, 0.4f, 0.2f);  // the restore gives up the floor, whose shape is another one now
    check("a change after the snapshot", true);
    std::string error;
    JAGE_CHECK(taken[0] != nullptr && taken[1] != nullptr && e::restore(skips->w, *taken[0], error) && e::restore(plans->w, *taken[1], error));
    check("a restore", true);
    for (Scene* s : {skips.get(), plans.get()}) { c::release(s->w); c::release_combines(s->w); }
    p::unbind_material(kIce);
    p::unbind_material(kMud);
}

// Costs (manual 35, "Standing colliders"): a sync of 50 movers beside 0, 1,500 and 6,000 standing meshes, boxes and triggers, with the skip and with a full walk.
JAGE_TEST(standing_cost, a_sync_beside_standing_colliders) {
    for (const int standing : {0, 1500, 6000})
        for (const bool every : {true, false}) {
            e::World w;
            field(w, standing, 50);
            p::detail::plan_every_body(w, every);
            for (int i = 0; i < 3; ++i) p::step(w, kStep);
            std::vector<double> sync, step;
            for (int i = 0; i < 60; ++i) {
                const std::int64_t t0 = jage::platform::monotonic_ns();
                p::step(w, kStep);
                const std::int64_t t1 = jage::platform::monotonic_ns();
                p::sync(w);
                sync.push_back(static_cast<double>(jage::platform::monotonic_ns() - t1) / 1000);
                step.push_back(static_cast<double>(t1 - t0) / 1000);
            }
            std::ranges::sort(sync);
            std::ranges::sort(step);
            std::printf("    %4d standing, %s: sync %.1f us, step %.1f us (medians of 60), %u bodies planned\n", standing, every ? "every body planned" : "what changed planned", sync[30], step[30], p::detail::planned_bodies(w));
            JAGE_CHECK(every || p::detail::planned_bodies(w) == 50);
        }
}
