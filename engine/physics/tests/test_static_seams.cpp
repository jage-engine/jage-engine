// Static seams: bodies, wheels and characters cross flush boxes, hulls, meshes, heightfields and streamed chunks without ghost bumps (manual 35).
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "far_worlds.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/snapshot.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"
#include "weld.hpp"

namespace p = jage::physics;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {

constexpr float kDt = 1.0f / 60;
constexpr int kMeasured = 260;
constexpr float kGravityStep = 9.81f / 60;
constexpr float kPi = 3.14159265358979323846f;
constexpr std::uint64_t kSmooth = 0x5EA0;  // a material without friction

enum class Lane { Reference, Equal, Alternating, Body, KerbAcross, KerbAtSeam, BeamRef, Beam };
const char* lane_name(Lane l) {
    switch (l) {
        case Lane::Reference: return "reference (one 40 m box)";
        case Lane::Equal: return "lane 1 (eight equal boxes)";
        case Lane::Alternating: return "lane 2 (alternating widths, T seams)";
        case Lane::Body: return "lane 3 (lane 2 under one static RigidBody)";
        case Lane::KerbAcross: return "K1 (a 2 cm kerb across the lane)";
        case Lane::KerbAtSeam: return "K2 (the next box 2 cm higher)";
        case Lane::BeamRef: return "beam reference (one 40 x 0.4 m box)";
        case Lane::Beam: return "beam lane (eight 5 x 0.4 m boxes)";
    }
    return "";
}

e::Entity slab(e::World& w, p::Vec3 center, p::Vec3 size) {
    const e::Entity x = w.create<Transform, p::Collider>();
    w.get<Transform>(x)->position = center;
    w.get<p::Collider>(x)->size = size;
    return x;
}

e::Entity hull_slab(e::World& w, p::Vec3 center, p::Vec3 size) {
    const e::Entity x = w.create<Transform, p::Collider>();
    w.get<Transform>(x)->position = center;
    p::Collider& c = *w.get<p::Collider>(x);
    c.shape = p::ShapeKind::Convex;
    c.size = {1, 1, 1};
    p::ShapeData d;
    const float hx = size.x * 0.5f, hy = size.y * 0.5f, hz = size.z * 0.5f;
    for (const float sx : {-hx, hx})
        for (const float sy : {-hy, hy})
            for (const float sz : {-hz, hz}) d.points.push_back({sx, sy, sz});
    p::set_shape_data(w, x, std::move(d));
    return x;
}

void build(e::World& w, Lane lane) {
    p::link_physics_components();
    switch (lane) {
        case Lane::Reference: slab(w, {20, -0.5f, 0}, {40, 1, 3}); return;
        case Lane::Equal: for (int i = 0; i < 8; ++i) slab(w, {2.5f + 5.0f * static_cast<float>(i), -0.5f, 0}, {5, 1, 3}); return;
        case Lane::Alternating: for (int i = 0; i < 8; ++i) slab(w, {2.5f + 5.0f * static_cast<float>(i), -0.5f, 0}, {5, 1, i % 2 == 0 ? 1.0f : 3.0f}); return;
        case Lane::Body: {
            const e::Entity body = w.create<Transform, p::RigidBody>();
            w.get<p::RigidBody>(body)->motion = p::MotionType::Static;
            for (int i = 0; i < 8; ++i) JAGE_CHECK(e::set_parent(w, slab(w, {2.5f + 5.0f * static_cast<float>(i), -0.5f, 0}, {5, 1, i % 2 == 0 ? 1.0f : 3.0f}), body));
            return;
        }
        case Lane::KerbAcross: slab(w, {20, -0.5f, 0}, {40, 1, 3}); slab(w, {20, 0.01f, 0}, {0.2f, 0.02f, 3}); return;
        case Lane::KerbAtSeam: slab(w, {10, -0.5f, 0}, {20, 1, 3}); slab(w, {30, -0.48f, 0}, {20, 1, 3}); return;
        case Lane::BeamRef: slab(w, {20, -0.5f, 0}, {40, 1, 0.4f}); return;
        case Lane::Beam: for (int i = 0; i < 8; ++i) slab(w, {2.5f + 5.0f * static_cast<float>(i), -0.5f, 0}, {5, 1, 0.4f}); return;
    }
}

enum class Mover { Sphere, Wheel, Capsule, ThinBox, ThinBoard, Saddle, CastSphere };
struct Start { p::Vec3 at{}; float pitch_deg = 0, roll_deg = 0; };

e::Entity mover(e::World& w, Mover m, const Start& s) {
    p::bind_material(kSmooth, {{}, 0, 0});
    const e::Entity b = w.create<Transform, p::RigidBody, p::Collider>();
    Transform& tr = *w.get<Transform>(b);
    tr.position = s.at;
    const float half = -s.pitch_deg * 0.5f * kPi / 180.0f, roll = s.roll_deg * 0.5f * kPi / 180.0f;
    const float cz = std::cos(half), sz = std::sin(half), cx = std::cos(roll), sx = std::sin(roll);
    tr.rotation = {cz * sx, sz * sx, sz * cx, cz * cx};
    p::RigidBody& rb = *w.get<p::RigidBody>(b);
    rb.linear_damping = rb.angular_damping = 0;
    rb.allow_sleep = false;
    p::Collider& c = *w.get<p::Collider>(b);
    switch (m) {
        case Mover::Sphere:
        case Mover::CastSphere: {
            const float r = m == Mover::Sphere ? 0.25f : 0.1f, v = m == Mover::Sphere ? 8.0f : 20.0f;
            c.shape = p::ShapeKind::Sphere;
            c.size = {2 * r, 2 * r, 2 * r};
            if (m == Mover::CastSphere) c.material.id = kSmooth;
            rb.linear_velocity = {v, 0, 0};
            if (m == Mover::Sphere) rb.angular_velocity = {0, 0, -v / r};
            if (m == Mover::CastSphere) rb.quality = p::MotionQuality::Continuous;
            return b;
        }
        case Mover::Wheel: {
            // Cylinder of radius 0.35 m and width 0.24 m rotated 90 deg around x so its axis lies along z and rolls along +x.
            const float r = 0.35f, v = 8.0f;
            c.shape = p::ShapeKind::Cylinder;
            c.size = {2 * r, 0.24f, 2 * r};
            const float rx = 0.5f * kPi * 0.5f;
            tr.rotation = {std::sin(rx), 0, 0, std::cos(rx)};
            rb.linear_velocity = {v, 0, 0};
            rb.angular_velocity = {0, 0, -v / r};
            return b;
        }
        case Mover::Capsule: {
            c.shape = p::ShapeKind::Capsule;
            c.size = {0.4f, 1.0f, 0.4f};
            c.material.id = kSmooth;
            tr.rotation = {0, 0, std::sin(0.25f * kPi), std::cos(0.25f * kPi)};
            rb.linear_velocity = {8, 0, 0};
            return b;
        }
        case Mover::ThinBox:
        case Mover::ThinBoard: {
            c.shape = p::ShapeKind::Box;
            c.size = {0.6f, m == Mover::ThinBox ? 0.04f : 0.02f, 0.6f};
            c.material.id = kSmooth;
            rb.linear_velocity = {8, 0, 0};
            return b;
        }
        case Mover::Saddle: {
            c.shape = p::ShapeKind::Box;
            c.size = {0.6f, 0.04f, 0.6f};
            c.material.id = kSmooth;
            rb.linear_velocity = {8, 0, 0};
            for (const float sz_off : {-0.3f, 0.3f}) {
                const e::Entity wing = w.create<Transform, p::Collider>();
                w.get<Transform>(wing)->position = {0, -0.32f, sz_off};
                p::Collider& wc = *w.get<p::Collider>(wing);
                wc.size = {0.6f, 0.6f, 0.1f};
                wc.material.id = kSmooth;
                JAGE_CHECK(e::set_parent(w, wing, b));
            }
            return b;
        }
    }
    return b;
}

struct Run {
    float max_vy = 0, max_yaw = 0, max_impact = 0, max_pitch = 0, end_speed = 0, end_x = 0, end_y = 0;
    float seam_depth = -1.0f;
    bool seam_center_below = false;
};

Run measure(e::World& w, e::Entity b, int steps = kMeasured, float half_height = 0.0f) {
    Run out;
    for (int i = 0; i < steps; ++i) {
        p::step(w, kDt);
        const p::RigidBody& rb = *w.get_read<p::RigidBody>(b);
        const Transform& tr = *w.get_read<Transform>(b);
        if (half_height > 0.0f && out.seam_depth < 0.0f && tr.position.x + 0.30f >= 5.0f) {
            out.seam_depth = -(tr.position.y - half_height);
            out.seam_center_below = tr.position.y < 0.0f;
        }
        out.max_vy = std::max(out.max_vy, std::fabs(rb.linear_velocity.y));
        out.max_yaw = std::max(out.max_yaw, std::fabs(rb.angular_velocity.y));
        const float pitch = std::fabs(std::asin(std::clamp(2 * (tr.rotation.w * tr.rotation.z + tr.rotation.x * tr.rotation.y), -1.0f, 1.0f))) * 180.0f / kPi;
        out.max_pitch = std::max(out.max_pitch, pitch);
        for (const p::ContactEvent& ev : p::take_events(w))
            if (i >= 3 && ev.kind == p::ContactEvent::Kind::CollisionEnter && (ev.a == b || ev.b == b))
                out.max_impact = std::max(out.max_impact, std::max(0.0f, std::fabs(ev.speed) - kGravityStep));
    }
    const p::RigidBody& rb = *w.get_read<p::RigidBody>(b);
    const Transform& tr = *w.get_read<Transform>(b);
    out.end_speed = rb.linear_velocity.x;
    out.end_x = tr.position.x;
    out.end_y = tr.position.y;
    return out;
}

Run run_lane(Lane lane, Mover m, const Start& s, int steps = kMeasured) {
    e::World w;
    build(w, lane);
    const e::Entity b = mover(w, m, s);
    const Run r = measure(w, b, steps);
    p::release(w);
    return r;
}

bool within(const Run& r, const Run& ref, float dv, float dyaw, float dimpact) {
    return r.max_vy <= ref.max_vy + dv && r.max_impact <= ref.max_impact + dimpact && std::fabs(r.end_speed - ref.end_speed) <= 0.05f &&
           r.max_yaw <= ref.max_yaw + dyaw && std::fabs(r.end_x - ref.end_x) <= 0.1f;
}

p::StaticRecord box_record(std::uint64_t id, p::Vec3 center, p::Vec3 size, float friction = 0.5f) {
    p::StaticRecord r;
    r.stable_id = id;
    r.shape = p::ShapeKind::Box;
    r.size = size;
    r.friction = friction;
    r.matrix[9] = center.x;
    r.matrix[10] = center.y;
    r.matrix[11] = center.z;
    return r;
}

p::StaticRecord tilted_box_record(std::uint64_t id, p::Vec3 center, p::Vec3 size, float slope_rad) {
    p::StaticRecord r;
    r.stable_id = id;
    r.shape = p::ShapeKind::Box;
    r.size = size;
    const float c = std::cos(slope_rad), s = std::sin(slope_rad);
    r.matrix[0] = c;  r.matrix[1] = s;  r.matrix[2] = 0;
    r.matrix[3] = -s; r.matrix[4] = c;  r.matrix[5] = 0;
    r.matrix[6] = 0;  r.matrix[7] = 0;  r.matrix[8] = 1;
    r.matrix[9] = center.x; r.matrix[10] = center.y; r.matrix[11] = center.z;
    return r;
}

}  // namespace

// Flush static boxes (equal, alternating/T-seams, compound) with rolling sphere, rolling wheel and cast sphere; kerbs still stop them.
JAGE_TEST(seams, a_ball_rolling_over_flush_static_boxes_feels_no_seam) {
    const Start ball_start{{1, 0.25f, 0}};
    const Run ref = run_lane(Lane::Reference, Mover::Sphere, ball_start);
    for (const Lane l : {Lane::Equal, Lane::Alternating, Lane::Body}) {
        const Run r = run_lane(l, Mover::Sphere, ball_start);
        std::printf("sphere %s: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f (ref %.5f / %.5f / %.5f / %.3f)\n",
                    lane_name(l), static_cast<double>(r.max_vy), static_cast<double>(r.max_impact), static_cast<double>(r.end_speed), static_cast<double>(r.end_x),
                    static_cast<double>(ref.max_vy), static_cast<double>(ref.max_impact), static_cast<double>(ref.end_speed), static_cast<double>(ref.end_x));
        JAGE_CHECK(within(r, ref, 0.01f, 0.1f, 0.05f));
    }
    const Start wheel_start{{1, 0.35f, 0}};
    const Run wref = run_lane(Lane::Reference, Mover::Wheel, wheel_start);
    for (const Lane l : {Lane::Equal, Lane::Alternating, Lane::Body}) {
        const Run r = run_lane(l, Mover::Wheel, wheel_start);
        std::printf("wheel %s: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f (ref %.5f / %.5f / %.5f / %.3f)\n",
                    lane_name(l), static_cast<double>(r.max_vy), static_cast<double>(r.max_impact), static_cast<double>(r.end_speed), static_cast<double>(r.end_x),
                    static_cast<double>(wref.max_vy), static_cast<double>(wref.max_impact), static_cast<double>(wref.end_speed), static_cast<double>(wref.end_x));
        JAGE_CHECK(within(r, wref, 0.01f, 0.1f, 0.05f));
    }
    for (const Lane l : {Lane::KerbAcross, Lane::KerbAtSeam}) {
        const Run r = run_lane(l, Mover::Sphere, ball_start);
        std::printf("kerb %s: end vx %.5f, max vy %.5f\n", lane_name(l), static_cast<double>(r.end_speed), static_cast<double>(r.max_vy));
        JAGE_CHECK(r.end_speed < 7.8f);
    }
    const Start cast_start{{1.15f, 0.09f, 0}};
    const Run cref = run_lane(Lane::Reference, Mover::CastSphere, cast_start, 100);
    const Run cl2 = run_lane(Lane::Alternating, Mover::CastSphere, cast_start, 100);
    std::printf("cast sphere lane 2: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f (ref %.5f / %.3f)\n",
                static_cast<double>(cl2.max_vy), static_cast<double>(cl2.max_impact), static_cast<double>(cl2.end_speed), static_cast<double>(cl2.end_x),
                static_cast<double>(cref.max_vy), static_cast<double>(cref.end_x));
    JAGE_CHECK(within(cl2, cref, 0.01f, 0.1f, 0.05f));
}

// Thin box (rest, sunk 1.5 cm, pitched), thin board, saddle and lying capsule cross flush static boxes without catching.
JAGE_TEST(seams, a_thin_box_and_a_lying_capsule_slide_over_flush_static_boxes_without_a_catch) {
    struct Case { const char* name; Mover m; Start start; Lane ref; bool beam; float half_h; bool face_case; };
    const Case cases[] = {
        {"capsule", Mover::Capsule, {{0.77f, 0.20f, 0}}, Lane::Reference, false, 0.0f, false},
        {"thin box rest", Mover::ThinBox, {{0.69f, 0.02f, 0}}, Lane::Reference, false, 0.0f, false},
        {"thin box sunk 1.5 cm", Mover::ThinBox, {{0.695f, 0.005f, 0}}, Lane::Reference, false, 0.02f, true},
        {"thin box pitched 0.1 deg", Mover::ThinBox, {{0.695f, 0.021f, 0}, 0.1f, 0}, Lane::Reference, false, 0.0f, false},
        {"thin board 1.4 cm deep", Mover::ThinBoard, {{0.695f, -0.004f, 0}}, Lane::Reference, false, 0.01f, true},
        {"saddle on beam", Mover::Saddle, {{0.69f, 0.02f, 0}}, Lane::BeamRef, true, 0.0f, false},
    };
    for (const Case& c : cases) {
        const Run ref = run_lane(c.ref, c.m, c.start);
        const std::vector<Lane> lanes = c.beam ? std::vector<Lane>{Lane::Beam} : std::vector<Lane>{Lane::Equal, Lane::Alternating, Lane::Body};
        for (const Lane l : lanes) {
            e::World w;
            build(w, l);
            const e::Entity b = mover(w, c.m, c.start);
            std::vector<p::detail::ContactSeen> seen;
            if (c.face_case) p::detail::trace_static_contacts(w, &seen);
            const Run r = measure(w, b, kMeasured, c.half_h);
            if (c.face_case) p::detail::trace_static_contacts(w, nullptr);
            p::release(w);
            std::uint32_t face_discards = 0;
            for (const p::detail::ContactSeen& cs : seen)
                if (cs.discarded == p::detail::WeldClause::Face && cs.normal.x <= -0.9998477f && cs.point.y < -0.002f) ++face_discards;
            std::printf("%s %s: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f, seam_depth %.4f, face_discards %u (ref %.5f / %.5f / %.3f)\n",
                        c.name, lane_name(l), static_cast<double>(r.max_vy), static_cast<double>(r.max_impact), static_cast<double>(r.end_speed), static_cast<double>(r.end_x),
                        static_cast<double>(r.seam_depth), face_discards,
                        static_cast<double>(ref.max_vy), static_cast<double>(ref.end_speed), static_cast<double>(ref.end_x));
            if (c.face_case) {
                JAGE_CHECK(r.seam_depth >= 0.012f && r.seam_depth <= 0.020f);
                if (c.m == Mover::ThinBoard) JAGE_CHECK(r.seam_center_below);
                JAGE_CHECK(face_discards > 0);
            }
            JAGE_CHECK(within(r, ref, 0.01f, 0.02f, 0.05f));
        }
    }
}

// 400 km out a float holds 3 cm: the welds are compared in double and stay as good as at the origin.
JAGE_TEST(seams, flush_static_boxes_far_from_the_world_origin_have_no_seam_either) {
    struct Case { const char* name; Mover m; Start start; };
    const Case cases[] = {{"ball", Mover::Sphere, {{1, 0.25f, 0}}}, {"thin box", Mover::ThinBox, {{0.69f, 0.02f, 0}}}};
    for (const Case& c : cases) {
        const Run ref = run_lane(Lane::Reference, c.m, c.start);
        for (const Lane l : {Lane::Equal, Lane::Alternating}) {
            e::World w;
            p::link_physics_components();
            auto* origin = w.get<jage::scene::SceneOrigin>(w.create<jage::scene::SceneOrigin>());
            origin->space = jage::scene::WorldSpace::Flat;
            origin->ecef = {400000.0137, 0.0, 700000.0071};
            build(w, l);
            const Run r = measure(w, mover(w, c.m, c.start));
            p::release(w);
            std::printf("%s %s at 400 km: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f (ref %.5f / %.5f / %.5f / %.3f)\n", c.name, lane_name(l),
                        static_cast<double>(r.max_vy), static_cast<double>(r.max_impact), static_cast<double>(r.end_speed), static_cast<double>(r.end_x),
                        static_cast<double>(ref.max_vy), static_cast<double>(ref.max_impact), static_cast<double>(ref.end_speed), static_cast<double>(ref.end_x));
            JAGE_CHECK(within(r, ref, 0.01f, 0.02f, 0.05f));
        }
    }
}

// Surface kind: flush static Convex hull entities crossed by a rolling sphere, rolling wheel and sliding thin box.
JAGE_TEST(seams, a_ball_and_wheel_cross_flush_static_convex_hulls_without_a_seam) {
    const auto run_hulls = [](Mover m, const Start& s) {
        e::World w;
        p::link_physics_components();
        for (int i = 0; i < 8; ++i) hull_slab(w, {2.5f + 5.0f * static_cast<float>(i), -0.5f, 0}, {5, 1, 3});
        const e::Entity b = mover(w, m, s);
        const Run r = measure(w, b);
        JAGE_CHECK(p::stats(w).welded_edges > 0);
        p::release(w);
        return r;
    };
    const Run sref = run_lane(Lane::Reference, Mover::Sphere, {{1, 0.25f, 0}});
    const Run sh = run_hulls(Mover::Sphere, {{1, 0.25f, 0}});
    std::printf("convex hulls sphere: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f\n",
                static_cast<double>(sh.max_vy), static_cast<double>(sh.max_impact), static_cast<double>(sh.end_speed), static_cast<double>(sh.end_x));
    JAGE_CHECK(within(sh, sref, 0.01f, 0.1f, 0.05f));

    const Run wref = run_lane(Lane::Reference, Mover::Wheel, {{1, 0.35f, 0}});
    const Run wh = run_hulls(Mover::Wheel, {{1, 0.35f, 0}});
    std::printf("convex hulls wheel: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f\n",
                static_cast<double>(wh.max_vy), static_cast<double>(wh.max_impact), static_cast<double>(wh.end_speed), static_cast<double>(wh.end_x));
    JAGE_CHECK(within(wh, wref, 0.01f, 0.1f, 0.05f));

    const Run bref = run_lane(Lane::Reference, Mover::ThinBox, {{0.695f, 0.005f, 0}});
    const Run bh = run_hulls(Mover::ThinBox, {{0.695f, 0.005f, 0}});
    std::printf("convex hulls thin box sunk: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f\n",
                static_cast<double>(bh.max_vy), static_cast<double>(bh.max_impact), static_cast<double>(bh.end_speed), static_cast<double>(bh.end_x));
    JAGE_CHECK(within(bh, bref, 0.01f, 0.02f, 0.05f));
}

// Surface kind: static triangle Mesh and Csg Exact (enhanced internal edge removal) crossed by sphere, wheel and sliding box.
JAGE_TEST(seams, a_ball_and_wheel_cross_a_static_mesh_and_csg_exact_without_internal_edge_kicks) {
    // 40 m x 4 m flat triangulated grid with 0.5 m quad pitch and alternating diagonals.
    const auto make_grid_mesh = [](e::World& w) {
        p::link_physics_components();
        const e::Entity m = w.create<Transform, p::Collider>();
        w.get<p::Collider>(m)->shape = p::ShapeKind::Mesh;
        w.get<p::Collider>(m)->size = {1, 1, 1};
        p::ShapeData d;
        constexpr int nx = 81, nz = 9;
        for (int iz = 0; iz < nz; ++iz)
            for (int ix = 0; ix < nx; ++ix)
                d.points.push_back({0.5f * static_cast<float>(ix), 0.0f, -2.0f + 0.5f * static_cast<float>(iz)});
        for (int iz = 0; iz < nz - 1; ++iz)
            for (int ix = 0; ix < nx - 1; ++ix) {
                const auto v00 = static_cast<std::uint32_t>(iz * nx + ix);
                const auto v10 = v00 + 1;
                const auto v01 = v00 + nx;
                const auto v11 = v01 + 1;
                if ((ix + iz) % 2 == 0) {
                    d.indices.insert(d.indices.end(), {v00, v01, v11, v00, v11, v10});
                } else {
                    d.indices.insert(d.indices.end(), {v00, v01, v10, v10, v01, v11});
                }
            }
        p::set_shape_data(w, m, std::move(d));
    };
    const Run sref = run_lane(Lane::Reference, Mover::Sphere, {{1, 0.25f, 0}});
    const Run wref = run_lane(Lane::Reference, Mover::Wheel, {{1, 0.35f, 0}});
    const Run bref = run_lane(Lane::Reference, Mover::ThinBox, {{0.695f, 0.005f, 0}});
    for (const auto& [name, mv, st, ref] : std::vector<std::tuple<const char*, Mover, Start, Run>>{
             {"mesh sphere", Mover::Sphere, {{1, 0.25f, 0}}, sref},
             {"mesh wheel", Mover::Wheel, {{1, 0.35f, 0}}, wref},
             {"mesh thin box sunk", Mover::ThinBox, {{0.695f, 0.005f, 0}}, bref},
         }) {
        e::World w;
        make_grid_mesh(w);
        const e::Entity b = mover(w, mv, st);
        const Run r = measure(w, b);
        std::printf("%s: max vy %.5f, max yaw %.5f, impact %.5f, end vx %.5f, end x %.3f\n",
                    name, static_cast<double>(r.max_vy), static_cast<double>(r.max_yaw), static_cast<double>(r.max_impact), static_cast<double>(r.end_speed), static_cast<double>(r.end_x));
        JAGE_CHECK(within(r, ref, 0.15f, mv == Mover::Wheel ? 0.5f : 0.1f, 0.05f));
        p::release(w);
    }
    // Flat 1 m quad mesh (uniform diagonals): sphere stays within 0.01 m/s of the reference.
    {
        e::World w;
        p::link_physics_components();
        const e::Entity m = w.create<Transform, p::Collider>();
        w.get<p::Collider>(m)->shape = p::ShapeKind::Mesh;
        p::ShapeData d;
        constexpr int nx = 41, nz = 5;
        for (int iz = 0; iz < nz; ++iz)
            for (int ix = 0; ix < nx; ++ix) d.points.push_back({static_cast<float>(ix), 0.0f, -2.0f + static_cast<float>(iz)});
        for (int iz = 0; iz < nz - 1; ++iz)
            for (int ix = 0; ix < nx - 1; ++ix) {
                const auto v00 = static_cast<std::uint32_t>(iz * nx + ix);
                d.indices.insert(d.indices.end(), {v00, v00 + nx, v00 + nx + 1, v00, v00 + nx + 1, v00 + 1});
            }
        p::set_shape_data(w, m, std::move(d));
        const e::Entity b = mover(w, Mover::Sphere, {{1, 0.25f, 0}});
        const Run r = measure(w, b);
        std::printf("mesh 1m uniform sphere: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f\n",
                    static_cast<double>(r.max_vy), static_cast<double>(r.max_impact), static_cast<double>(r.end_speed), static_cast<double>(r.end_x));
        JAGE_CHECK(within(r, sref, 0.01f, 0.1f, 0.05f));
        p::release(w);
    }
    // Csg Exact: 40 m slab with side notches carved along the edges so its top face is triangulated with internal edges.
    for (const auto& [name, mv, st, ref] : std::vector<std::tuple<const char*, Mover, Start, Run>>{
             {"csg exact sphere", Mover::Sphere, {{1, 0.25f, 0}}, sref},
             {"csg exact wheel", Mover::Wheel, {{1, 0.35f, 0}}, wref},
             {"csg exact thin box sunk", Mover::ThinBox, {{0.695f, 0.005f, 0}}, bref},
         }) {
        e::World w;
        p::link_physics_components();
        jage::csg::link_csg_components();
        const e::Entity csg = w.create<Transform, jage::csg::CsgBody, p::Collider>();
        w.get<Transform>(csg)->position = {20, -0.5f, 0};
        w.add(csg, e::type_id<jage::scene::LocalToWorld>());
        w.get<jage::scene::LocalToWorld>(csg)->value = jage::scene::local_matrix(*w.get_read<Transform>(csg));
        jage::csg::CsgBody& cb = *w.get<jage::csg::CsgBody>(csg);
        cb.source = {jage::csg::CsgShapeKind::Box, {40, 1, 4}, 24, {}};
        cb.collider = jage::csg::CsgColliderMode::Exact;
        w.get<p::Collider>(csg)->shape = p::ShapeKind::Csg;
        for (int i = 1; i < 8; ++i) {
            const double nx = 5.0 * static_cast<double>(i);
            (void)jage::csg::carve(w, csg, jage::csg::CsgOp::Subtract,
                                   jage::csg::CsgShape{jage::csg::CsgShapeKind::Box, {0.4f, 1.4f, 0.8f}, 24, {}},
                                   jage::csg::Mat4d::translation({nx, -0.5, 1.8}));
        }
        jage::csg::update(w, true);
        const e::Entity b = mover(w, mv, st);
        const Run r = measure(w, b);
        std::printf("%s: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f\n",
                    name, static_cast<double>(r.max_vy), static_cast<double>(r.max_impact), static_cast<double>(r.end_speed), static_cast<double>(r.end_x));
        JAGE_CHECK(within(r, ref, 0.01f, 0.1f, 0.05f));
        p::release(w);
    }
}

// Surface kind: entity Heightfield collider (no apron) crossed by sphere, wheel and sliding thin box.
JAGE_TEST(seams, a_ball_and_wheel_cross_a_static_heightfield_without_internal_edge_kicks) {
    const auto make_hf = [](e::World& w) {
        p::link_physics_components();
        const e::Entity hf = w.create<Transform, p::Collider>();
        w.get<Transform>(hf)->position = {20, 0, 0};
        p::Collider& c = *w.get<p::Collider>(hf);
        c.shape = p::ShapeKind::Heightfield;
        c.size = {1, 1, 1};
        p::ShapeData d;
        d.samples = 81;
        d.spacing = 0.5f;
        d.heights.assign(std::size_t{d.samples} * d.samples, 0.0f);
        p::set_shape_data(w, hf, std::move(d));
    };
    const Run sref = run_lane(Lane::Reference, Mover::Sphere, {{1, 0.25f, 0}});
    const Run wref = run_lane(Lane::Reference, Mover::Wheel, {{1, 0.35f, 0}});
    const Run bref = run_lane(Lane::Reference, Mover::ThinBox, {{0.695f, 0.005f, 0}});
    for (const auto& [name, mv, st, ref] : std::vector<std::tuple<const char*, Mover, Start, Run>>{
             {"heightfield sphere", Mover::Sphere, {{1, 0.25f, 0}}, sref},
             {"heightfield wheel", Mover::Wheel, {{1, 0.35f, 0}}, wref},
             {"heightfield thin box sunk", Mover::ThinBox, {{0.695f, 0.005f, 0}}, bref},
         }) {
        e::World w;
        make_hf(w);
        const e::Entity b = mover(w, mv, st);
        const Run r = measure(w, b);
        std::printf("%s: max vy %.5f, max yaw %.5f, impact %.5f, end vx %.5f, end x %.3f\n",
                    name, static_cast<double>(r.max_vy), static_cast<double>(r.max_yaw), static_cast<double>(r.max_impact), static_cast<double>(r.end_speed), static_cast<double>(r.end_x));
        JAGE_CHECK(within(r, ref, 0.15f, mv == Mover::Wheel ? 0.5f : 0.1f, 0.05f));
        p::release(w);
    }
}

// Surface kind: streamed static blocks (intra-block, cross-chunk and entity-to-block seams), arrival-order determinism and chunk removal.
JAGE_TEST(seams, bodies_and_wheels_cross_streamed_static_block_chunk_seams_deterministically) {
    const auto prepare_chunk = [](std::uint32_t c) {
        p::StaticRecord recs[2] = {
            box_record(static_cast<std::uint64_t>(c) * 10u + 1u, {5.0f * static_cast<float>(c) + 1.25f, -0.5f, 0}, {2.5f, 1, 3}),
            box_record(static_cast<std::uint64_t>(c) * 10u + 2u, {5.0f * static_cast<float>(c) + 3.75f, -0.5f, 0}, {2.5f, 1, 3}),
        };
        p::StaticBlockDesc d;
        d.chunk = c;
        d.origin = {5.0f * static_cast<float>(c), 0, 0};
        d.records = recs;
        p::PreparedBlock blk;
        std::string err;
        JAGE_CHECK(p::prepare_static_block(d, blk, err) && err.empty());
        return blk;
    };
    const auto run_chunks = [&](Mover m, const Start& st, const std::vector<std::uint32_t>& commit_order, bool remove_recommit, std::uint64_t& hash_out) {
        e::World w;
        p::link_physics_components();
        std::string err;
        JAGE_CHECK(p::reserve_static_blocks(w, 8, 4, err) && err.empty());
        for (const std::uint32_t c : commit_order) {
            p::PreparedBlock blk = prepare_chunk(c);
            std::span<p::PreparedBlock> one(&blk, 1);
            JAGE_CHECK(p::commit_static_blocks(w, one, err) && err.empty());
        }
        if (remove_recommit) {
            const std::uint32_t gone[1] = {4};
            JAGE_CHECK(p::remove_static_blocks(w, gone) == 1);
            p::PreparedBlock blk = prepare_chunk(4);
            std::span<p::PreparedBlock> one(&blk, 1);
            JAGE_CHECK(p::commit_static_blocks(w, one, err) && err.empty());
        }
        const e::Entity b = mover(w, m, st);
        const Run r = measure(w, b);
        JAGE_CHECK(p::stats(w).welded_edges > 0);
        hash_out = p::state_hash(w);
        p::release(w);
        return r;
    };
    const std::vector<std::uint32_t> fwd{0, 1, 2, 3, 4, 5, 6, 7};
    const std::vector<std::uint32_t> rev{7, 6, 5, 4, 3, 2, 1, 0};
    const Run sref = run_lane(Lane::Reference, Mover::Sphere, {{1, 0.25f, 0}});
    const Run wref = run_lane(Lane::Reference, Mover::Wheel, {{1, 0.35f, 0}});
    const Run bref = run_lane(Lane::Reference, Mover::ThinBox, {{0.695f, 0.005f, 0}});

    std::uint64_t h_fwd = 0, h_rev = 0, h_re = 0;
    const Run sf = run_chunks(Mover::Sphere, {{1, 0.25f, 0}}, fwd, false, h_fwd);
    const Run sr = run_chunks(Mover::Sphere, {{1, 0.25f, 0}}, rev, false, h_rev);
    const Run sre = run_chunks(Mover::Sphere, {{1, 0.25f, 0}}, fwd, true, h_re);
    std::printf("chunks sphere fwd/rev/recommit: max vy %.5f/%.5f/%.5f, end x %.3f, hashes %016llx %016llx %016llx\n",
                static_cast<double>(sf.max_vy), static_cast<double>(sr.max_vy), static_cast<double>(sre.max_vy), static_cast<double>(sf.end_x),
                static_cast<unsigned long long>(h_fwd), static_cast<unsigned long long>(h_rev), static_cast<unsigned long long>(h_re));
    JAGE_CHECK(within(sf, sref, 0.01f, 0.1f, 0.05f));
    JAGE_CHECK(h_fwd == h_rev && h_fwd == h_re);

    std::uint64_t hw = 0, hb = 0;
    const Run wf = run_chunks(Mover::Wheel, {{1, 0.35f, 0}}, fwd, false, hw);
    std::printf("chunks wheel: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f\n",
                static_cast<double>(wf.max_vy), static_cast<double>(wf.max_impact), static_cast<double>(wf.end_speed), static_cast<double>(wf.end_x));
    JAGE_CHECK(within(wf, wref, 0.01f, 0.1f, 0.05f));

    const Run bf = run_chunks(Mover::ThinBox, {{0.695f, 0.005f, 0}}, fwd, false, hb);
    std::printf("chunks thin box sunk: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f\n",
                static_cast<double>(bf.max_vy), static_cast<double>(bf.max_impact), static_cast<double>(bf.end_speed), static_cast<double>(bf.end_x));
    JAGE_CHECK(within(bf, bref, 0.01f, 0.02f, 0.05f));

    // Entity static box [0..5] flush with streamed static blocks [5..40]: sphere crosses entity-block seam smoothly.
    {
        e::World w;
        p::link_physics_components();
        slab(w, {2.5f, -0.5f, 0}, {5, 1, 3});
        std::string err;
        JAGE_CHECK(p::reserve_static_blocks(w, 8, 4, err) && err.empty());
        for (std::uint32_t c = 1; c < 8; ++c) {
            p::PreparedBlock blk = prepare_chunk(c);
            std::span<p::PreparedBlock> one(&blk, 1);
            JAGE_CHECK(p::commit_static_blocks(w, one, err) && err.empty());
        }
        const e::Entity b = mover(w, Mover::Sphere, {{1, 0.25f, 0}});
        const Run eb = measure(w, b);
        std::printf("entity-to-chunk sphere: max vy %.5f, impact %.5f, end vx %.5f, end x %.3f\n",
                    static_cast<double>(eb.max_vy), static_cast<double>(eb.max_impact), static_cast<double>(eb.end_speed), static_cast<double>(eb.end_x));
        JAGE_CHECK(within(eb, sref, 0.01f, 0.1f, 0.05f));
        p::release(w);
    }

    // Removing chunk 4 drops its welds so a sphere falls into the gap at x = 20 instead of crossing an invisible bridge.
    {
        e::World w;
        p::link_physics_components();
        std::string err;
        JAGE_CHECK(p::reserve_static_blocks(w, 8, 4, err) && err.empty());
        for (std::uint32_t c = 0; c < 8; ++c) {
            p::PreparedBlock blk = prepare_chunk(c);
            std::span<p::PreparedBlock> one(&blk, 1);
            JAGE_CHECK(p::commit_static_blocks(w, one, err) && err.empty());
        }
        const std::uint32_t gone[1] = {4};
        JAGE_CHECK(p::remove_static_blocks(w, gone) == 1);
        const e::Entity b = mover(w, Mover::Sphere, {{18, 0.25f, 0}});
        const Run fell = measure(w, b, 60);
        std::printf("chunk 4 removed: sphere end x %.3f y %.3f\n", static_cast<double>(fell.end_x), static_cast<double>(fell.end_y));
        JAGE_CHECK(fell.end_y < -0.5f);
        p::release(w);
    }
}

// Characters (move and CharacterMotor) walk over flush static boxes, sloped ramps, streamed chunk seams, meshes and heightfields cleanly.
JAGE_TEST(seams, a_character_walks_over_flush_boxes_mesh_heightfield_and_chunk_seams_without_a_catch) {
    // 1. Character walking up a 15-deg sloped ramp made of two flush static boxes vs one continuous ramp, and across a chunk seam.
    constexpr float slope = 15.0f * kPi / 180.0f;
    const float cs = std::cos(slope), sn = std::sin(slope);
    const p::Quat q_slope{0, 0, std::sin(slope * 0.5f), std::cos(slope * 0.5f)};
    const auto walk_ramp = [&](int mode) {
        e::World w;
        p::link_physics_components();
        if (mode == 0) {
            // Reference: single 20 m tilted box whose top surface passes through (0, 0, 0).
            const e::Entity r = slab(w, {10.0f * cs + 0.5f * sn, 10.0f * sn - 0.5f * cs, 0}, {20, 1, 4});
            w.get<Transform>(r)->rotation = q_slope;
        } else if (mode == 1) {
            // Two flush 10 m tilted entity boxes meeting at distance 10 m along the ramp.
            for (const float d : {5.0f, 15.0f}) {
                const e::Entity r = slab(w, {d * cs + 0.5f * sn, d * sn - 0.5f * cs, 0}, {10, 1, 4});
                w.get<Transform>(r)->rotation = q_slope;
            }
        } else {
            // Two flush 10 m tilted streamed chunk blocks meeting at distance 10 m along the ramp.
            std::string err;
            JAGE_CHECK(p::reserve_static_blocks(w, 2, 4, err) && err.empty());
            for (std::uint32_t c = 0; c < 2; ++c) {
                const float d = c == 0 ? 5.0f : 15.0f;
                p::StaticRecord rec = tilted_box_record(c + 1u, {d * cs + 0.5f * sn, d * sn - 0.5f * cs, 0}, {10, 1, 4}, slope);
                p::StaticBlockDesc desc;
                desc.chunk = c;
                desc.origin = {d * cs, d * sn, 0};
                desc.records = std::span<const p::StaticRecord>(&rec, 1);
                p::PreparedBlock blk;
                JAGE_CHECK(p::prepare_static_block(desc, blk, err) && err.empty());
                std::span<p::PreparedBlock> one(&blk, 1);
                JAGE_CHECK(p::commit_static_blocks(w, one, err) && err.empty());
            }
        }
        p::sync(w);
        p::MoveSettings ms;
        ms.step_height = 0.0f;
        ms.skin = 0.002f;
        p::Vec3 pos{1.0f * cs, 1.0f * sn + 0.002f, 0};
        std::uint32_t steps_taken = 0, ungrounded = 0;
        for (int i = 0; i < 110; ++i) {
            const p::MoveResult r = p::move(w, pos, {8.0f * kDt, -9.81f * kDt * kDt, 0}, ms);
            pos = r.position;
            if (r.stepped) ++steps_taken;
            if (!r.grounded) ++ungrounded;
        }
        p::release(w);
        return std::tuple<p::Vec3, std::uint32_t, std::uint32_t>{pos, steps_taken, ungrounded};
    };
    const auto [ref_pos, ref_step, ref_un] = walk_ramp(0);
    const auto [ent_pos, ent_step, ent_un] = walk_ramp(1);
    const auto [blk_pos, blk_step, blk_un] = walk_ramp(2);
    std::printf("character 15-deg ramp ref/ent/blk: x %.4f/%.4f/%.4f y %.4f/%.4f/%.4f ungrounded %u/%u/%u\n",
                static_cast<double>(ref_pos.x), static_cast<double>(ent_pos.x), static_cast<double>(blk_pos.x),
                static_cast<double>(ref_pos.y), static_cast<double>(ent_pos.y), static_cast<double>(blk_pos.y),
                ref_un, ent_un, blk_un);
    JAGE_CHECK(std::fabs(ent_pos.x - ref_pos.x) < 0.02f && std::fabs(ent_pos.y - ref_pos.y) < 0.02f && ent_un == 0);
    JAGE_CHECK(std::fabs(blk_pos.x - ref_pos.x) < 0.02f && std::fabs(blk_pos.y - ref_pos.y) < 0.02f && blk_un == 0);

    // 2. Horizontal sphere sweep touching a flush floor of two static boxes (entities and chunks) does not stop at x = 5.
    for (const bool as_chunks : {false, true}) {
        e::World w;
        p::link_physics_components();
        if (!as_chunks) {
            slab(w, {2.5f, -0.5f, 0}, {5, 1, 3});
            slab(w, {7.5f, -0.5f, 0}, {5, 1, 3});
        } else {
            std::string err;
            JAGE_CHECK(p::reserve_static_blocks(w, 2, 4, err) && err.empty());
            for (std::uint32_t c = 0; c < 2; ++c) {
                p::StaticRecord rec = box_record(c + 1u, {2.5f + 5.0f * static_cast<float>(c), -0.5f, 0}, {5, 1, 3});
                p::StaticBlockDesc desc;
                desc.chunk = c;
                desc.origin = {5.0f * static_cast<float>(c), 0, 0};
                desc.records = std::span<const p::StaticRecord>(&rec, 1);
                p::PreparedBlock blk;
                JAGE_CHECK(p::prepare_static_block(desc, blk, err) && err.empty());
                std::span<p::PreparedBlock> one(&blk, 1);
                JAGE_CHECK(p::commit_static_blocks(w, one, err) && err.empty());
            }
        }
        p::sync(w);
        p::QueryShape qs;
        qs.kind = p::QueryShapeKind::Sphere;
        qs.size = {0.5f, 0.5f, 0.5f};
        p::Hit h;
        // Downward sweep 2 cm before seam (x = 4.98) and on seam (x = 5.0): sharp static boxes have no 5 cm fillet groove or tilted normal.
        for (const float sx : {4.98f, 5.00f}) {
            const bool hit = p::sweep(w, qs, {sx, 1.0f, 0}, {0, -1, 0}, 2.0f, h);
            std::printf("downward sweep flush %s x=%.2f: hit=%d y=%.5f normal=(%.4f,%.4f,%.4f)\n",
                        as_chunks ? "chunks" : "entities", static_cast<double>(sx), hit ? 1 : 0, static_cast<double>(h.point.y),
                        static_cast<double>(h.normal.x), static_cast<double>(h.normal.y), static_cast<double>(h.normal.z));
            JAGE_CHECK(hit && std::fabs(h.point.y) < 0.0005f && h.normal.y > 0.9999f);
        }
        // Character walking across the 5 cm fillet zone x = 4.90..5.10: no y dip and vertical ground normal at every step.
        p::MoveSettings ms;
        ms.skin = 0.001f;
        p::Vec3 cpos{4.90f, 0.05f, 0};
        const p::MoveResult land = p::move(w, cpos, {0, -0.2f, 0}, ms);
        JAGE_CHECK(land.grounded && land.position.y >= 0.0f && land.ground_normal.y > 0.9999f && p::stats(w).welded_edges > 0);
        cpos = land.position;
        float min_y = cpos.y, min_ny = land.ground_normal.y;
        for (int s = 0; s < 20; ++s) {
            const p::MoveResult r = p::move(w, cpos, {0.01f, -0.01f, 0}, ms);
            cpos = r.position;
            min_y = std::min(min_y, cpos.y);
            min_ny = std::min(min_ny, r.ground_normal.y);
            JAGE_CHECK(r.grounded);
        }
        std::printf("character crossing flush %s seam [4.90..5.10]: min_y=%.5f min_ny=%.5f welded=%u\n",
                    as_chunks ? "chunks" : "entities", static_cast<double>(min_y), static_cast<double>(min_ny), p::stats(w).welded_edges);
        JAGE_CHECK(min_y >= 0.0f && min_ny > 0.9999f);
        p::release(w);
    }

    // 3. CharacterMotor running across triangulated Mesh floor, Heightfield floor, and flush static box entities.
    for (int surf = 0; surf < 3; ++surf) {
        e::World w;
        p::link_physics_components();
        if (surf == 0) {
            for (int i = 0; i < 8; ++i) slab(w, {2.5f + 5.0f * static_cast<float>(i), -0.5f, 0}, {5, 1, 3});
        } else if (surf == 1) {
            const e::Entity m = w.create<Transform, p::Collider>();
            w.get<p::Collider>(m)->shape = p::ShapeKind::Mesh;
            p::ShapeData d;
            constexpr int nx = 81, nz = 9;
            for (int iz = 0; iz < nz; ++iz)
                for (int ix = 0; ix < nx; ++ix) d.points.push_back({0.5f * static_cast<float>(ix), 0.0f, -2.0f + 0.5f * static_cast<float>(iz)});
            for (int iz = 0; iz < nz - 1; ++iz)
                for (int ix = 0; ix < nx - 1; ++ix) {
                    const auto v00 = static_cast<std::uint32_t>(iz * nx + ix);
                    d.indices.insert(d.indices.end(), {v00, v00 + nx, v00 + nx + 1, v00, v00 + nx + 1, v00 + 1});
                }
            p::set_shape_data(w, m, std::move(d));
        } else {
            const e::Entity hf = w.create<Transform, p::Collider>();
            w.get<Transform>(hf)->position = {20, 0, 0};
            w.get<p::Collider>(hf)->shape = p::ShapeKind::Heightfield;
            p::ShapeData d;
            d.samples = 81;
            d.spacing = 0.5f;
            d.heights.assign(std::size_t{d.samples} * d.samples, 0.0f);
            p::set_shape_data(w, hf, std::move(d));
        }
        const e::Entity ch = w.create<Transform, p::CharacterMotor>();
        w.get<Transform>(ch)->position = {1.0f, 0.01f, 0};
        p::sync(w);
        p::MotorInput in;
        in.x = 1.0f;
        std::uint32_t drops = 0;
        for (int i = 0; i < 240; ++i) {
            JAGE_CHECK(p::motor_step(w, ch, in, kDt));
            if (i > 10 && !w.get_read<p::CharacterMotor>(ch)->grounded) ++drops;
        }
        const p::Vec3 end = w.get_read<Transform>(ch)->position;
        std::printf("CharacterMotor surface %d: end x %.3f y %.5f grounded_drops %u\n", surf, static_cast<double>(end.x), static_cast<double>(end.y), drops);
        const float skin = w.get_read<p::CharacterMotor>(ch)->skin;
        JAGE_CHECK(end.x > 16.0f && std::fabs(end.y - skin) < 0.001f && drops == 0);
        p::release(w);
    }
}

// A rolling meadow of quarter metre triangles: a runner never stops on it, and its feet keep the skin's height over the ground.
JAGE_TEST(seams, a_character_runs_over_rolling_triangles_without_a_stop_or_a_bob) {
    const auto height = [](float x, float z) { return 0.35f * std::sin(0.62f * z) + 0.09f * std::sin(1.9f * z + 1.3f * x) + 0.05f * std::sin(2.7f * x - 0.8f * z); };
    for (const p::cases::World where : p::cases::kWorlds) for (const bool field : {false, true}) {
        e::World w;
        p::link_physics_components();
        p::cases::put_origin(w, where);
        const e::Entity ground = w.create<Transform, p::Collider>();
        p::ShapeData d;
        constexpr int n = 161;
        constexpr float step = 0.25f;
        const auto at = [&](int ix, int iz) { return height(step * static_cast<float>(ix - n / 2), step * static_cast<float>(iz - n / 2)); };
        if (field) {
            w.get<p::Collider>(ground)->shape = p::ShapeKind::Heightfield;
            d.samples = n;
            d.spacing = step;
            for (int iz = 0; iz < n; ++iz)
                for (int ix = 0; ix < n; ++ix) d.heights.push_back(at(ix, iz));
        } else {
            w.get<p::Collider>(ground)->shape = p::ShapeKind::Mesh;
            for (int iz = 0; iz < n; ++iz)
                for (int ix = 0; ix < n; ++ix) d.points.push_back({step * static_cast<float>(ix - n / 2), at(ix, iz), step * static_cast<float>(iz - n / 2)});
            for (int iz = 0; iz < n - 1; ++iz)
                for (int ix = 0; ix < n - 1; ++ix) {
                    const auto v = static_cast<std::uint32_t>(iz * n + ix);
                    d.indices.insert(d.indices.end(), {v, v + n, v + 1, v + 1, v + n, v + n + 1});
                }
        }
        p::set_shape_data(w, ground, std::move(d));
        std::uint32_t stops = 0, steps = 0;
        float low = 1, high = -1;
        for (int run = 0; run < 24; run += where == p::cases::World::Near ? 1 : 6) {
            const e::Entity ch = w.create<Transform, p::CharacterMotor>();
            w.get<Transform>(ch)->position = {-3.0f + 0.27f * static_cast<float>(run), 1, -17};
            p::cases::put_character(w, where, ch, {});
            w.get<p::CharacterMotor>(ch)->run_speed = 3 + 0.11f * static_cast<float>(run);
            p::sync(w);
            p::MotorInput in;
            in.y = 1;
            for (int i = 0; i < 700; ++i) {
                const float before = w.get_read<Transform>(ch)->position.z;
                JAGE_CHECK(p::motor_step(w, ch, in, kDt));
                const p::Vec3 pos = w.get_read<Transform>(ch)->position;
                if (pos.z > 17) break;
                if (i < 90) continue;
                ++steps;
                const auto& m = *w.get_read<p::CharacterMotor>(ch);
                if (pos.z - before < 0.5f * m.run_speed * kDt) ++stops;
                p::QueryShape body;
                body.kind = p::QueryShapeKind::Capsule;
                body.size = {2 * m.radius, m.height, 2 * m.radius};
                p::Hit under;
                JAGE_CHECK(p::sweep(w, body, {pos.x, pos.y + 0.5f * m.height + 0.3f, pos.z}, {0, -1, 0}, 1, under));
                low = std::min(low, under.distance - 0.3f);
                high = std::max(high, under.distance - 0.3f);
            }
            w.destroy(ch);
        }
        std::printf("runner on rolling %s, %s: %u stops in %u steps, %.4f to %.4f m over the ground\n", field ? "heightfield" : "mesh", p::cases::name_of(where), stops, steps, static_cast<double>(low), static_cast<double>(high));
        JAGE_CHECK(stops == 0 && low > 0.02f && high < 0.03f);
        p::release(w);
    }
}

namespace {
// a square of `size` metres at height 0 from two triangles, their seam along z = x
e::Entity flat_triangles(e::World& w, float size) {
    p::link_physics_components();
    const e::Entity ground = w.create<Transform, p::Collider>();
    w.get<p::Collider>(ground)->shape = p::ShapeKind::Mesh;
    const float half = size * 0.5f;
    p::ShapeData d;
    d.points = {{-half, 0, -half}, {half, 0, -half}, {half, 0, half}, {-half, 0, half}};
    d.indices = {0, 2, 1, 0, 3, 2};
    p::set_shape_data(w, ground, std::move(d));
    return ground;
}
}  // namespace

// A character that crosses the seam of two large flat triangles keeps its height, whatever its way and speed.
JAGE_TEST(seams, a_character_keeps_its_height_over_the_seam_of_two_large_flat_triangles) {
    struct Spot { const char* name; p::ShapeKind shape; float size, along, height = 1.9f; };  // `along`: the place on the seam z = x
    constexpr Spot kSpots[] = {{"csg", p::ShapeKind::Csg, 1000, 0},     {"csg off its centre", p::ShapeKind::Csg, 1000, 137.3f},     {"csg", p::ShapeKind::Csg, 100, 0},
                               {"mesh", p::ShapeKind::Mesh, 1000, 0},   {"mesh off its centre", p::ShapeKind::Mesh, 1000, -211.7f}, {"terrain", p::ShapeKind::Heightfield, 1, 0.5f},
                               {"box", p::ShapeKind::Box, 1000, 0},      {"mesh, a body as high as wide", p::ShapeKind::Mesh, 1000, 0, 0.56f}};
    for (const Spot& spot : kSpots) {
        e::World w;
        p::link_physics_components();
        jage::csg::link_csg_components();
        if (spot.shape == p::ShapeKind::Mesh) {
            (void)flat_triangles(w, spot.size);
        } else {
            const e::Entity ground = spot.shape == p::ShapeKind::Csg ? w.create<Transform, p::Collider, jage::csg::CsgCombine>() : w.create<Transform, p::Collider>();
            const p::Vec3 extent{spot.size, 0.2f, spot.size};
            w.get<p::Collider>(ground)->shape = spot.shape;
            if (spot.shape == p::ShapeKind::Heightfield) {
                p::ShapeData d;
                d.samples = 33;
                d.spacing = spot.size;
                d.heights.assign(std::size_t{d.samples} * d.samples, 0.0f);
                p::set_shape_data(w, ground, std::move(d));
            } else {
                w.get<Transform>(ground)->position = {0, -0.1f, 0};
                w.get<p::Collider>(ground)->size = extent;
            }
            if (spot.shape == p::ShapeKind::Csg) {
                w.get<jage::csg::CsgCombine>(ground)->collider = jage::csg::CsgCollider::Exact;
                const e::Entity brush = w.create<Transform, jage::csg::CsgBrush>();
                w.get<jage::csg::CsgBrush>(brush)->size = extent;
                JAGE_CHECK(e::set_parent(w, brush, ground));
                jage::csg::update_combines(w, true);
            }
        }
        float low = 1, high = -1;
        std::uint32_t off = 0, steps = 0;
        const p::CharacterMotor speeds;
        for (const p::Gait gait : {p::Gait::Walk, p::Gait::Run, p::Gait::Sprint})
            for (int way = 0; way < 36; ++way) {
                const float yaw = 10.0f * static_cast<float>(way) + 1.7f, rad = yaw * kPi / 180;
                const float speed = gait == p::Gait::Walk ? speeds.walk_speed : gait == p::Gait::Run ? speeds.run_speed : speeds.sprint_speed;
                const float aside = 0.03f * static_cast<float>(way % 7) - 0.09f, back = 1.5f + 0.5f * speed * speed / speeds.acceleration;
                const e::Entity ch = w.create<Transform, p::CharacterMotor>();
                w.get<p::CharacterMotor>(ch)->height = spot.height;
                w.get<Transform>(ch)->position = {spot.along + aside - back * std::sin(rad), speeds.skin, spot.along - back * std::cos(rad)};
                p::sync(w);
                p::MotorInput in;
                in.y = 1;
                in.yaw = yaw;
                in.gait = gait;
                for (int i = 0; i < static_cast<int>(2 * back / speed / kDt); ++i) {
                    JAGE_CHECK(p::motor_step(w, ch, in, kDt));
                    const float y = w.get_read<Transform>(ch)->position.y;
                    low = std::min(low, y);
                    high = std::max(high, y);
                    off += std::fabs(y - speeds.skin) > 0.001f || !w.get_read<p::CharacterMotor>(ch)->grounded;
                    ++steps;
                }
                w.destroy(ch);
            }
        std::printf("%s, %.0f m: %u of %u steps off the skin's height, %.4f to %.4f m\n", spot.name, static_cast<double>(spot.size), off, steps, static_cast<double>(low), static_cast<double>(high));
        JAGE_CHECK(off == 0);
        p::release(w);
    }
}

// A capsule's, a box's and a ball's sweep straight down onto two large triangles or one large box ends on them, whatever the size.
JAGE_TEST(seams, a_capsule_a_box_and_a_ball_swept_down_onto_a_large_flat_ground_end_on_it) {
    std::uint64_t bits = 0;
    for (const bool boxed : {false, true})
        for (const float size : {100.0f, 1000.0f, 8000.0f}) {
            e::World w;
            const e::Entity ground = flat_triangles(w, size);
            if (boxed) {
                w.get<Transform>(ground)->position = {0, -0.1f, 0};
                w.get<p::Collider>(ground)->shape = p::ShapeKind::Box;
                w.get<p::Collider>(ground)->size = {size, 0.2f, size};
            }
            p::sync(w);
            for (const p::QueryShapeKind kind : {p::QueryShapeKind::Capsule, p::QueryShapeKind::Box, p::QueryShapeKind::Sphere}) {
                p::QueryShape shape;
                shape.kind = kind;
                shape.size = {0.56f, kind == p::QueryShapeKind::Sphere ? 0.56f : 1.9f, 0.56f};
                std::uint32_t wrong = 0;
                float early = 0, late = 0;
                for (int i = 0; i < 1681; ++i) {
                    const float x = -1.3f + 0.0173f * static_cast<float>(i / 41), z = x + 0.035f * static_cast<float>(i % 41 - 20);
                    p::Hit h;
                    const float off = p::sweep(w, shape, {x, 0.5f * shape.size.y + 0.4f, z}, {0, -1, 0}, 0.6f, h) ? h.distance - 0.4f : 1.0f;
                    for (const float value : {h.distance, h.normal.x, h.normal.y, h.normal.z}) bits = jage::core::hash_combine(bits, std::bit_cast<std::uint32_t>(value));
                    wrong += std::fabs(off) > 0.0005f;
                    early = std::min(early, off);
                    late = std::max(late, off);
                }
                std::printf("%s onto %s of %.0f m: %u of 1681 wrong, %.4f to %.4f m off\n", kind == p::QueryShapeKind::Box ? "box" : kind == p::QueryShapeKind::Sphere ? "ball" : "capsule", boxed ? "a box" : "two triangles",
                            static_cast<double>(size), wrong, static_cast<double>(early), static_cast<double>(late));
                JAGE_CHECK(wrong == 0);
            }
            p::release(w);
        }
    std::printf("the sweeps' bits: %016llx\n", static_cast<unsigned long long>(bits));
    JAGE_CHECK(bits == 0x7636debd32f6d627ull);
}

// Bug: a box that starts in contact with a large leaning triangle got its depth from the points of the search that had not converged.
JAGE_TEST(seams, a_box_that_starts_on_a_large_leaning_ground_is_pushed_out_along_the_grounds_normal) {
    struct Leaning { float size, lean; p::Vec3 box; float yaw; p::Vec3 at; };
    constexpr Leaning kStarts[] = {
        {2447.40869f, 9.81326962f, {3.34352946f, 1.46363544f, 0.543263137f}, 2.76315975f, {-0.367361069f, 1.01022732f, -0.843928695f}},
        {2447.40869f, 9.81326962f, {0.208259866f, 2.02346563f, 1.95520473f}, 1.29677558f, {0.913336277f, 0.970799863f, 0.529919386f}},
        {4850.4834f, 50.8387222f, {2.9346981f, 0.461888254f, 1.9418385f}, 3.01466298f, {0.186554193f, 1.07954407f, 0.433592737f}},
        {680.322388f, 59.2499428f, {0.330674708f, 1.00292206f, 0.158039853f}, 0.826515853f, {3.81294823f, -2.83058619f, 2.13870621f}},
        {5124.85547f, 51.7606773f, {2.9650054f, 1.68553448f, 1.00908327f}, 0.762425184f, {-0.614114761f, 0.745830774f, 1.45161247f}},
        {499.322601f, 51.7542229f, {0.374006808f, 0.0675497502f, 0.951317847f}, 3.04483557f, {0.301731348f, -0.102054507f, 0.596054494f}}};
    for (const Leaning& s : kStarts) {
        e::World w;
        const e::Entity ground = flat_triangles(w, s.size);
        const float lean = s.lean * kPi / 180, up_y = jage::core::detmath::cosf(lean), up_z = jage::core::detmath::sinf(lean);
        w.get<Transform>(ground)->rotation = {jage::core::detmath::sinf(lean / 2), 0, 0, jage::core::detmath::cosf(lean / 2)};
        p::sync(w);
        p::QueryShape shape;
        shape.kind = p::QueryShapeKind::Box;
        shape.size = s.box;
        shape.rotation = {0, jage::core::detmath::sinf(s.yaw / 2), 0, jage::core::detmath::cosf(s.yaw / 2)};
        p::Hit h;
        const bool hit = p::sweep(w, shape, s.at, {0, -1, 0}, 0.6f, h);
        const float along = h.normal.y * up_y + h.normal.z * up_z, off = h.point.y * up_y + h.point.z * up_z;
        std::printf("box on %.0f m at %.0f degrees: hit %d, normal (%.4f %.4f %.4f), %.6f of the ground's, contact %.5f m off it\n", static_cast<double>(s.size), static_cast<double>(s.lean), hit ? 1 : 0,
                    static_cast<double>(h.normal.x), static_cast<double>(h.normal.y), static_cast<double>(h.normal.z), static_cast<double>(along), static_cast<double>(off));
        JAGE_CHECK(hit && h.distance == 0 && along > 0.9999f && std::fabs(off) < 0.002f);
        p::release(w);
    }
}

// Bug: the contact of a box or a lying capsule that starts on a face lay up to half a metre beside both, and its normal was the way back.
JAGE_TEST(seams, a_shape_that_starts_on_a_face_has_its_contact_on_itself_and_on_the_face) {
    struct Ground { const char* name; p::ShapeKind shape; float size; };
    constexpr Ground kGrounds[] = {{"two triangles", p::ShapeKind::Mesh, 4}, {"two triangles", p::ShapeKind::Mesh, 1000}, {"a box", p::ShapeKind::Box, 4}, {"a cylinder", p::ShapeKind::Cylinder, 4}, {"a hull", p::ShapeKind::Convex, 4}};
    struct Cast { p::QueryShapeKind kind; p::Vec3 size; bool stands = false; };
    constexpr Cast kCasts[] = {{p::QueryShapeKind::Box, {1, 1, 1}},           {p::QueryShapeKind::Box, {0.5f, 1.8f, 0.5f}},      {p::QueryShapeKind::Box, {3.34f, 1.46f, 0.54f}},    {p::QueryShapeKind::Box, {0.2f, 2, 1.95f}},
                               {p::QueryShapeKind::Box, {2.93f, 0.46f, 1.94f}}, {p::QueryShapeKind::Box, {0.33f, 1, 0.16f}}, {p::QueryShapeKind::Capsule, {0.6f, 1.8f, 0.6f}}, {p::QueryShapeKind::Capsule, {0.2f, 3, 0.2f}},
                               {p::QueryShapeKind::Capsule, {0.6f, 1.8f, 0.6f}, true}, {p::QueryShapeKind::Sphere, {0.6f, 0.6f, 0.6f}, true}};
    constexpr p::Vec3 kWays[] = {{0, -1, 0}, {0.6f, -0.8f, 0}, {0.9950372f, -0.0995037f, 0}, {1, 0, 0}};
    for (const Ground& g : kGrounds) {
        e::World w;
        p::link_physics_components();
        const e::Entity ground = g.shape == p::ShapeKind::Mesh ? flat_triangles(w, g.size) : w.create<Transform, p::Collider>();
        if (g.shape != p::ShapeKind::Mesh) {
            w.get<p::Collider>(ground)->shape = g.shape;
            w.get<p::Collider>(ground)->size = g.shape == p::ShapeKind::Convex ? p::Vec3{1, 1, 1} : p::Vec3{g.size, 1, g.size};
            w.get<Transform>(ground)->position = {0, -0.5f, 0};
            if (g.shape == p::ShapeKind::Convex) {
                p::ShapeData d;
                for (const float y : {-0.5f, 0.5f})
                    for (int k = 0; k < 6; ++k) d.points.push_back({2 * jage::core::detmath::cosf(static_cast<float>(k) * kPi / 3), y, 2 * jage::core::detmath::sinf(static_cast<float>(k) * kPi / 3)});
                p::set_shape_data(w, ground, std::move(d));
            }
        }
        p::sync(w);
        const bool round = g.shape == p::ShapeKind::Cylinder || g.shape == p::ShapeKind::Convex;
        int starts[2] = {}, beside[2] = {}, off_face[2] = {};  // a sweep's contacts, an overlap's
        float worst[2] = {}, worst_face[2] = {};
        int wrong_way = 0, held_back = 0;  // starts whose normal is not the face's, and starts that hold a shape on its way up
        for (const Cast& cast : kCasts)
            for (int turn = 0; turn < 12; ++turn)
                for (int spot = 0; spot < 9; ++spot)
                    for (const float depth : {0.0f, 1e-6f, 1e-5f, 1e-4f, 1e-3f}) {
                        const bool box = cast.kind == p::QueryShapeKind::Box;
                        const float yaw = 0.27f * static_cast<float>(turn), c = jage::core::detmath::cosf(yaw), s = jage::core::detmath::sinf(yaw);
                        const float half_c = jage::core::detmath::cosf(yaw / 2), half_s = jage::core::detmath::sinf(yaw / 2), lie = std::sqrt(0.5f);
                        p::QueryShape shape;
                        shape.kind = cast.kind;
                        shape.size = cast.size;
                        shape.rotation = box || cast.stands ? p::Quat{0, half_s, 0, half_c} : p::Quat{half_s * lie, half_s * lie, half_c * lie, half_c * lie};
                        const float up = box || cast.stands ? cast.size.y * 0.5f : cast.size.x * 0.5f, core = (cast.size.y - cast.size.x) * 0.5f;
                        const p::Vec3 at{0.37f * static_cast<float>(spot % 3) - 0.31f, up - depth, 0.29f * static_cast<float>(spot / 3) - 0.33f};
                        const auto count = [&](int k, p::Vec3 point) {
                            const float x = c * (point.x - at.x) - s * (point.z - at.z), y = point.y - at.y, z = s * (point.x - at.x) + c * (point.z - at.z);
                            const float along = std::max(0.0f, std::fabs(cast.stands ? y : x) - core);  // a lying capsule's axis is x
                            const float beyond = box ? std::max({std::fabs(x) - cast.size.x * 0.5f, std::fabs(y) - up, std::fabs(z) - cast.size.z * 0.5f, 0.0f}) : std::max(0.0f, std::hypot(along, cast.stands ? x : y, z) - cast.size.x * 0.5f);
                            const float out = round ? std::hypot(point.x, point.z) - 2 : std::max(std::fabs(point.x), std::fabs(point.z)) - g.size * 0.5f;
                            const float from_face = std::max(std::fabs(point.y), out);
                            ++starts[k];
                            beside[k] += beyond > 0.001f ? 1 : 0;
                            off_face[k] += from_face > 0.001f ? 1 : 0;
                            worst[k] = std::max(worst[k], beyond);
                            worst_face[k] = std::max(worst_face[k], from_face);
                        };
                        p::Hit h;
                        for (const p::Vec3 way : kWays) {
                            if (!p::sweep(w, shape, at, way, 0.6f, h) || h.distance != 0) continue;
                            count(0, h.point);
                            wrong_way += h.normal.y < 0.999f ? 1 : 0;
                        }
                        held_back += p::sweep(w, shape, at, {0.6f, 0.8f, 0}, 0.6f, h) ? 1 : 0;
                        for (const p::Hit& o : p::overlap(w, shape, at)) count(1, o.point);
                    }
        // deep inside, the contact is where the way out ends, on the other's surface and beside the shape
        if (!(g.shape == p::ShapeKind::Mesh)) {
            p::QueryShape small;
            small.kind = p::QueryShapeKind::Box;
            small.size = {0.2f, 0.2f, 0.2f};
            p::Hit h;
            JAGE_CHECK(p::sweep(w, small, {0.3f, -0.2f, 0.4f}, {0, -1, 0}, 0.1f, h) && std::fabs(h.point.y) < 1e-3f && std::fabs(h.point.x - 0.3f) < 0.101f && std::fabs(h.point.z - 0.4f) < 0.101f);
            const std::vector<p::Hit> o = p::overlap(w, small, {0.3f, -0.2f, 0.4f});
            JAGE_CHECK(o.size() == 1 && std::fabs(o[0].point.y) < 1e-3f && std::fabs(o[0].point.x - 0.3f) < 0.101f && std::fabs(o[0].point.z - 0.4f) < 0.101f);
        }
        for (int k = 0; k < 2; ++k) {
            std::printf("%s on %s of %.0f m: %d contacts, %d beside the shape (worst %.4f m), %d off the face (worst %.4f m)\n", k == 0 ? "a sweep" : "an overlap", g.name, static_cast<double>(g.size), starts[k], beside[k],
                        static_cast<double>(worst[k]), off_face[k], static_cast<double>(worst_face[k]));
            JAGE_CHECK(starts[k] > 2400 && beside[k] == 0 && off_face[k] == 0);
        }
        std::printf("a sweep on %s of %.0f m: %d normals that are not the face's, %d ways up held back\n", g.name, static_cast<double>(g.size), wrong_way, held_back);
        JAGE_CHECK(wrong_way == 0 && held_back == 0);
        p::release(w);
    }
}

// The same on leaning grounds of 4 to 1000 m, for boxes on a face, an edge and a corner.
JAGE_TEST(seams, a_box_that_starts_on_a_leaning_ground_has_its_contact_on_itself_and_on_the_ground) {
    namespace dm = jage::core::detmath;
    std::uint32_t state = 12345;
    const auto pick = [&](float lo, float hi) {
        state = state * 1664525u + 1013904223u;
        return lo + (hi - lo) * (static_cast<float>(state >> 8) / 16777216.0f);
    };
    const auto about = [](int axis, float half) { return p::Quat{axis == 0 ? dm::sinf(half) : 0, axis == 1 ? dm::sinf(half) : 0, axis == 2 ? dm::sinf(half) : 0, dm::cosf(half)}; };
    const auto mul = [](p::Quat a, p::Quat b) {
        return p::Quat{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
    };
    const auto turn = [](p::Quat q, p::Vec3 v) {
        const p::Vec3 t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
        return p::Vec3{v.x + q.w * t.x + q.y * t.z - q.z * t.y, v.y + q.w * t.y + q.z * t.x - q.x * t.z, v.z + q.w * t.z + q.x * t.y - q.y * t.x};
    };
    constexpr float kDepths[] = {0, 1e-5f, 1e-4f, 1e-3f};
    for (const bool triangles : {true, false})
        for (const float size : {4.0f, 100.0f, 1000.0f}) {
            int starts = 0, beside = 0, off = 0, leaning = 0;
            float worst = 0, worst_off = 0;
            for (int g = 0; g < 10; ++g) {
                e::World w;
                p::link_physics_components();
                const float lean = pick(0, kPi / 3), spin = pick(0, 2 * kPi);
                const p::Quat ground = mul(about(1, spin * 0.5f), about(0, lean * 0.5f));
                const p::Vec3 up = turn(ground, {0, 1, 0});
                const e::Entity e = triangles ? flat_triangles(w, size) : w.create<Transform, p::Collider>();
                w.get<Transform>(e)->rotation = ground;
                if (!triangles) {
                    w.get<p::Collider>(e)->shape = p::ShapeKind::Box;
                    w.get<p::Collider>(e)->size = {size, 1, size};
                    w.get<Transform>(e)->position = {-0.5f * up.x, -0.5f * up.y, -0.5f * up.z};
                }
                p::sync(w);
                for (int i = 0; i < 300; ++i) {
                    p::QueryShape q;
                    q.kind = p::QueryShapeKind::Box;
                    q.size = {pick(0.1f, 3.5f), pick(0.1f, 3.5f), pick(0.1f, 3.5f)};
                    const float yaw = pick(0, kPi), pitch = i % 3 > 0 ? pick(0.1f, 0.6f) : 0, roll = i % 3 > 1 ? pick(0.1f, 0.6f) : 0;  // on a face, an edge, a corner
                    const p::Quat pose = mul(about(1, yaw), mul(about(0, pitch), about(2, roll)));
                    q.rotation = mul(ground, pose);
                    float low = 0;
                    for (int c = 0; c < 8; ++c) low = std::min(low, turn(pose, {q.size.x * ((c & 1) != 0 ? 0.5f : -0.5f), q.size.y * ((c & 2) != 0 ? 0.5f : -0.5f), q.size.z * ((c & 4) != 0 ? 0.5f : -0.5f)}).y);
                    const p::Vec3 at = turn(ground, {pick(-0.3f, 0.3f), -low - kDepths[i % 4], pick(-0.3f, 0.3f)});
                    p::Hit h;
                    if (!p::sweep(w, q, at, {-up.x, -up.y, -up.z}, 0.6f, h) || h.distance != 0) continue;
                    ++starts;
                    const p::Vec3 in = turn({-q.rotation.x, -q.rotation.y, -q.rotation.z, q.rotation.w}, {h.point.x - at.x, h.point.y - at.y, h.point.z - at.z});
                    const float beyond = std::max({std::fabs(in.x) - q.size.x * 0.5f, std::fabs(in.y) - q.size.y * 0.5f, std::fabs(in.z) - q.size.z * 0.5f, 0.0f});
                    const float height = std::fabs(h.point.x * up.x + h.point.y * up.y + h.point.z * up.z);
                    beside += beyond > 0.001f ? 1 : 0;
                    off += height > 0.001f ? 1 : 0;
                    leaning += h.normal.x * up.x + h.normal.y * up.y + h.normal.z * up.z < 0.9999f ? 1 : 0;
                    worst = std::max(worst, beyond);
                    worst_off = std::max(worst_off, height);
                }
                p::release(w);
            }
            std::printf("boxes on a leaning %s of %.0f m: %d starts, %d contacts beside the box (worst %.4f m), %d off the ground (worst %.4f m), %d normals that are not its own\n", triangles ? "square of triangles" : "box",
                        static_cast<double>(size), starts, beside, static_cast<double>(worst), off, static_cast<double>(worst_off), leaning);
            JAGE_CHECK(starts > 2980 && beside == 0 && off == 0 && leaning == 0);
        }
}

// Guard of the face clause: a box sliding at a side face that a flush slab covers only in part stops beside and under the slab.
JAGE_TEST(seams, a_box_still_stops_at_a_side_face_no_neighbour_covers) {
    const auto side_case = [](float y, float z, float floor_y, float floor_len) {
        e::World w;
        p::link_physics_components();
        slab(w, {2.5f, -0.5f, 0}, {5, 1, 2});
        slab(w, {7.5f, -1.5f, 0}, {5, 3, 6});
        if (floor_len > 0) slab(w, {floor_len * 0.5f, floor_y - 0.5f, z}, {floor_len, 1, 2});
        const e::Entity b = mover(w, Mover::ThinBox, {{0.695f, y, z}});
        if (floor_len == 0) w.get<p::RigidBody>(b)->gravity_scale = 0;
        std::vector<p::detail::ContactSeen> seen;
        p::detail::trace_static_contacts(w, &seen);
        const Run r = measure(w, b, 120);
        p::detail::trace_static_contacts(w, nullptr);
        std::uint32_t matched = 0, discarded = 0;
        for (const p::detail::ContactSeen& c : seen) {
            if (c.matched != p::detail::WeldClause::None) ++matched;
            if (c.discarded != p::detail::WeldClause::None) ++discarded;
        }
        p::release(w);
        return std::tuple<float, float, std::uint32_t, std::uint32_t>{r.end_x, r.end_speed, matched, discarded};
    };
    const auto [ux, uv, um, ud] = side_case(-1.5f, 0.0f, 0, 0);
    const auto [bx, bv, bm, bd] = side_case(-0.005f, 2.0f, 0, 0);
    const auto [lx, lv, lm, ld] = side_case(0.005f, 2.0f, -0.015f, 5.0f);
    std::printf("guard under/beside/step: x %.4f/%.4f/%.4f, vx %.4f/%.4f/%.4f, matched %u/%u/%u, discarded %u/%u/%u\n",
                static_cast<double>(ux), static_cast<double>(bx), static_cast<double>(lx),
                static_cast<double>(uv), static_cast<double>(bv), static_cast<double>(lv),
                um, bm, lm, ud, bd, ld);
    JAGE_CHECK(ux < 4.75f && bx < 4.75f && lx < 4.75f);
    JAGE_CHECK(ud == 0 && bd == 0 && ld == 0);
}

// A thin box sunk 1.5 cm into a kerb or wall flush with the floor rests as beside a twin that welds nothing.
JAGE_TEST(seams, a_thin_box_sunk_into_a_kerb_or_a_wall_flush_with_the_floor_stays_on_the_floor) {
    p::link_physics_components();
    struct Rest { float y = 0; std::uint32_t welded = 0, discarded = 0; };
    const auto rest = [](float height, float width, const Start& at) {
        e::World w;
        slab(w, {20, -0.5f, 0}, {40, 1, 3});
        slab(w, {20, height * 0.5f, 0}, {0.2f, height, width});
        const e::Entity b = mover(w, Mover::ThinBox, at);
        w.get<p::Collider>(b)->material = {};
        w.get<p::RigidBody>(b)->linear_velocity = {0, 0, 0};
        std::vector<p::detail::ContactSeen> seen;
        p::detail::trace_static_contacts(w, &seen);
        for (int i = 0; i < 120; ++i) p::step(w, kDt);
        p::detail::trace_static_contacts(w, nullptr);
        Rest r;
        r.y = w.get_read<Transform>(b)->position.y;
        r.welded = p::stats(w).welded_edges;
        for (const p::detail::ContactSeen& c : seen)
            if (c.discarded != p::detail::WeldClause::None) ++r.discarded;
        p::release(w);
        return r;
    };
    const Start cases[] = {
        {{19.615f, 0.02f, 0}, 0, 0},
        {{19.615f, 0.02f, 1.215f}, 0, 1.0f},
        {{19.615f, 0.02f, 1.215f}, 0.1f, 1.0f},
    };
    for (const float height : {0.02f, 0.5f})
        for (const Start& st : cases) {
            const Rest fl = rest(height, 3.0f, st), tw = rest(height, 3.1f, st);
            JAGE_CHECK(fl.welded > 0 && tw.welded == 0 && fl.discarded == 0);
            JAGE_CHECK(std::fabs(fl.y - tw.y) < 0.001f);
        }
}

// A trigger body moved over flush static boxes keeps its enter and exit timing.
JAGE_TEST(seams, a_trigger_over_flush_static_boxes_keeps_its_enter_and_exit_timing) {
    e::World w;
    build(w, Lane::Equal);
    const e::Entity t = w.create<Transform, p::RigidBody, p::Collider>();
    w.get<Transform>(t)->position = {1.0f, 0.25f, 0};
    w.get<p::RigidBody>(t)->motion = p::MotionType::Kinematic;
    p::Collider& c = *w.get<p::Collider>(t);
    c.shape = p::ShapeKind::Sphere;
    c.size = {1, 1, 1};
    c.trigger = true;
    std::vector<float> enter_x, exit_x;
    for (int i = 0; i < kMeasured; ++i) {
        p::step(w, kDt);
        const float x = w.get_read<Transform>(t)->position.x;
        for (const p::ContactEvent& ev : p::take_events(w)) {
            if (i == 0) continue;
            if (ev.kind == p::ContactEvent::Kind::TriggerEnter) enter_x.push_back(x);
            if (ev.kind == p::ContactEvent::Kind::TriggerExit) exit_x.push_back(x);
        }
        w.get<Transform>(t)->position.x = x + 8 * kDt;
    }
    const float enters[] = {4.733f, 9.800f, 14.733f, 19.800f, 24.733f, 29.800f, 34.733f};
    const float exits[] = {5.667f, 10.600f, 15.667f, 20.600f, 25.667f, 30.600f};
    JAGE_CHECK(enter_x.size() == std::size(enters) && exit_x.size() == std::size(exits));
    for (std::size_t k = 0; k < std::size(enters) && k < enter_x.size(); ++k) JAGE_CHECK(std::fabs(enter_x[k] - enters[k]) < 0.001f);
    for (std::size_t k = 0; k < std::size(exits) && k < exit_x.size(); ++k) JAGE_CHECK(std::fabs(exit_x[k] - exits[k]) < 0.001f);
    p::release(w);
}

// A plank bearing on a floor edge under a flush kerb with 3 cm lip and its centre beyond the side plane keeps its floor end.
JAGE_TEST(seams, a_plank_from_a_floor_edge_under_a_flush_kerb_to_a_lower_ledge_keeps_its_floor_end) {
    p::link_physics_components();
    struct Rest {
        float y = 0, z = 0;
        std::uint32_t welded = 0, matched_under = 0, discarded = 0;
        bool all_reaches_in_band = true;
    };
    const auto rest = [](float height, float width) {
        e::World w;
        slab(w, {20, -0.5f, 0}, {40, 1, 3});
        slab(w, {20, height * 0.5f, 0}, {0.2f, height, width});
        slab(w, {19.5f, -0.52f, 2.2f}, {1.0f, 1.0f, 0.6f});
        const Start at{{19.615f, 0.0065f, 1.77f}, 0.1f, 2.9f};
        const e::Entity b = mover(w, Mover::ThinBox, at);
        w.get<p::Collider>(b)->material = {};
        w.get<p::RigidBody>(b)->linear_velocity = {0, 0, 0};
        std::vector<p::detail::ContactSeen> seen;
        p::detail::trace_static_contacts(w, &seen);
        for (int i = 0; i < 120; ++i) p::step(w, kDt);
        p::detail::trace_static_contacts(w, nullptr);
        Rest r;
        const p::Vec3 pos = w.get_read<Transform>(b)->position;
        r.y = pos.y;
        r.z = pos.z;
        r.welded = p::stats(w).welded_edges;
        for (const p::detail::ContactSeen& c : seen) {
            if (c.normal.y < 0.5f || std::fabs(c.point.y) > 0.005f) continue;
            if (c.matched != p::detail::WeldClause::None) {
                if (c.point.x >= 19.901f && c.point.x <= 20.099f) ++r.matched_under;
                if (c.reach < 0.026f || c.reach > 0.036f) r.all_reaches_in_band = false;
            }
            if (c.discarded != p::detail::WeldClause::None) ++r.discarded;
        }
        p::release(w);
        return r;
    };
    for (const float height : {0.02f, 0.5f}) {
        const Rest fl = rest(height, 3.0f), tw = rest(height, 3.1f);
        JAGE_CHECK(fl.welded > 0 && tw.welded == 0);
        JAGE_CHECK(std::fabs(fl.y - tw.y) < 0.001f && std::fabs(fl.z - tw.z) < 0.001f);
        JAGE_CHECK(fl.matched_under > 0 && fl.discarded == 0 && fl.all_reaches_in_band);
    }
}


// Sweeping past a flush neighbour excluded by QueryFilter::ignore or ignore_also still hits the remaining box.
JAGE_TEST(seams, a_sweep_ignoring_one_flush_box_still_hits_its_neighbour) {
    e::World w;
    p::link_physics_components();
    const e::Entity s = slab(w, {2.5f, -0.5f, 0}, {5, 1, 3});
    const e::Entity t = slab(w, {7.5f, -0.5f, 0}, {5, 1, 3});
    p::sync(w);
    JAGE_CHECK(p::stats(w).welded_edges > 0);
    p::QueryShape qs;
    qs.kind = p::QueryShapeKind::Sphere;
    qs.size = {0.5f, 0.5f, 0.5f};
    for (const bool use_also : {false, true}) {
        p::QueryFilter f;
        if (use_also) f.ignore_also = s;
        else f.ignore = s;
        p::Hit h;
        const bool hit = p::sweep(w, qs, {4.97f, 1.0f, 0}, {0, -1, 0}, 2.0f, h, f);
        std::printf("sweep ignore=%s at (4.97,1,0): hit=%d body=%llu normal=(%.3f,%.3f,%.3f)\n",
                    use_also ? "ignore_also" : "ignore", hit ? 1 : 0, static_cast<unsigned long long>(h.body.id()),
                    static_cast<double>(h.normal.x), static_cast<double>(h.normal.y), static_cast<double>(h.normal.z));
        JAGE_CHECK(hit && h.body == t);
    }
    p::release(w);
}

// Restoring held static bodies after a lag-compensation pose updates the weld table before the next sync.
JAGE_TEST(seams, a_lag_compensation_restore_restores_static_welds_before_the_next_sync) {
    e::World w;
    p::link_physics_components();
    const e::Entity s = slab(w, {2.5f, -0.5f, 0}, {5, 1, 3});
    slab(w, {7.5f, -0.5f, 0}, {5, 1, 3});
    p::sync(w);
    const std::uint32_t initial = p::stats(w).welded_edges;
    JAGE_CHECK(initial > 0);
    p::BodyHold hold;
    const e::Entity one[1] = {s};
    p::hold_bodies(w, one, hold);
    w.get<Transform>(s)->position = {2.5f, 4.5f, 0};
    p::pose_bodies(w, one);
    JAGE_CHECK(p::stats(w).welded_edges == 0);
    p::restore_bodies(w, hold);
    std::printf("lag-comp restore_bodies welded_edges: initial=%u after_restore=%u\n", initial, p::stats(w).welded_edges);
    JAGE_CHECK(p::stats(w).welded_edges == initial);
    p::release(w);
}

// Static blocks precompute intra-part and inter-part welds on prepare/restore, keep them across take, and scale incrementally.
JAGE_TEST(seams, static_block_welds_cover_multi_layer_groups_restore_and_take_recommit) {
    // 1. Two flush layer groups inside one block: welds survive save/restore and take/recommit and remove seam bumps.
    std::vector<p::StaticRecord> recs;
    for (int i = 0; i < 8; ++i) {
        p::StaticRecord r = box_record(static_cast<std::uint64_t>(i + 1), {2.5f + 5.0f * static_cast<float>(i), -0.5f, 0}, {5, 1, 3});
        r.layer = static_cast<std::uint8_t>(i % 2);
        recs.push_back(r);
    }
    p::StaticBlockDesc d;
    d.chunk = 0;
    d.records = recs;
    p::PreparedBlock prepared, restored, taken;
    std::string err;
    JAGE_CHECK(p::prepare_static_block(d, prepared, err) && err.empty());
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::save_static_block(prepared, bytes, err) && err.empty());
    JAGE_CHECK(p::restore_static_block(d, bytes, restored, err) && err.empty());
    {
        e::World w;
        p::link_physics_components();
        JAGE_CHECK(p::reserve_static_blocks(w, 2, 4, err) && err.empty());
        JAGE_CHECK(p::commit_static_blocks(w, std::span<p::PreparedBlock>(&restored, 1), err) && err.empty());
        const std::uint32_t edges_restored = p::stats(w).welded_edges;
        JAGE_CHECK(edges_restored > 0);
        JAGE_CHECK(p::take_static_block(w, 0, taken));
        JAGE_CHECK(p::stats(w).welded_edges == 0);
        JAGE_CHECK(p::commit_static_blocks(w, std::span<p::PreparedBlock>(&taken, 1), err) && err.empty());
        JAGE_CHECK(p::stats(w).welded_edges == edges_restored);
        const Run sref = run_lane(Lane::Reference, Mover::Sphere, {{1, 0.25f, 0}});
        const e::Entity b = mover(w, Mover::Sphere, {{1, 0.25f, 0}});
        const Run r = measure(w, b);
        std::printf("two-group restored+taken sphere: max vy %.5f, welded=%u\n", static_cast<double>(r.max_vy), edges_restored);
        JAGE_CHECK(within(r, sref, 0.01f, 0.1f, 0.05f));
        p::release(w);
    }

    // 2. Cost with 16 resident flush blocks (8x8 = 64 boxes each, 1024 boxes total) committing and removing block 16.
    {
        e::World w;
        p::link_physics_components();
        JAGE_CHECK(p::reserve_static_blocks(w, 20, 4, err) && err.empty());
        const auto make_grid_block = [&](std::uint32_t chunk) {
            std::vector<p::StaticRecord> grid;
            grid.reserve(64);
            const float ox = static_cast<float>(chunk) * 16.0f;
            for (int z = 0; z < 8; ++z)
                for (int x = 0; x < 8; ++x)
                    grid.push_back(box_record((static_cast<std::uint64_t>(chunk + 1) << 16) | static_cast<std::uint64_t>(z * 8 + x),
                                              {ox + 2.0f * static_cast<float>(x) + 1.0f, -0.5f, 2.0f * static_cast<float>(z) + 1.0f}, {2, 1, 2}));
            p::StaticBlockDesc bd;
            bd.chunk = chunk;
            bd.origin = {ox, 0, 0};
            bd.records = grid;
            p::PreparedBlock blk;
            JAGE_CHECK(p::prepare_static_block(bd, blk, err) && err.empty());
            return blk;
        };
        for (std::uint32_t c = 0; c < 16; ++c) {
            p::PreparedBlock blk = make_grid_block(c);
            JAGE_CHECK(p::commit_static_blocks(w, std::span<p::PreparedBlock>(&blk, 1), err) && err.empty());
        }
        const std::uint32_t resident_edges = p::stats(w).welded_edges;
        p::PreparedBlock extra = make_grid_block(16);
        std::int64_t c0 = jage::platform::thread_cpu_ns();
        JAGE_CHECK(p::commit_static_blocks(w, std::span<p::PreparedBlock>(&extra, 1), err) && err.empty());
        const double commit_us = static_cast<double>(jage::platform::thread_cpu_ns() - c0) / 1000.0;
        const std::uint32_t c16[1] = {16};
        c0 = jage::platform::thread_cpu_ns();
        JAGE_CHECK(p::remove_static_blocks(w, c16) == 1);
        const double remove_us = static_cast<double>(jage::platform::thread_cpu_ns() - c0) / 1000.0;
        std::printf("16 resident flush blocks (%u edges): chunk 16 commit %.1f us, remove %.1f us\n", resident_edges, commit_us, remove_us);
        JAGE_CHECK(p::stats(w).welded_edges == resident_edges);
        p::release(w);
    }

    // 3. Cost with two overlapping layer groups of 1000 records each inside one chunk.
    {
        std::vector<p::StaticRecord> recs2;
        recs2.reserve(2000);
        for (int i = 0; i < 2000; ++i) {
            const int gx = i % 50, gz = i / 50;
            p::StaticRecord r = box_record(static_cast<std::uint64_t>(i + 1), {static_cast<float>(gx) * 2.0f + 1.0f, -0.5f, static_cast<float>(gz) * 2.0f + 1.0f}, {2, 1, 2});
            r.layer = static_cast<std::uint8_t>((gx + gz) % 2);
            recs2.push_back(r);
        }
        p::StaticBlockDesc bd;
        bd.chunk = 0;
        bd.records = recs2;
        p::PreparedBlock blk;
        std::int64_t c0 = jage::platform::thread_cpu_ns();
        JAGE_CHECK(p::prepare_static_block(bd, blk, err) && err.empty());
        const double prep_us = static_cast<double>(jage::platform::thread_cpu_ns() - c0) / 1000.0;
        e::World w;
        p::link_physics_components();
        JAGE_CHECK(p::reserve_static_blocks(w, 2, 4, err) && err.empty());
        c0 = jage::platform::thread_cpu_ns();
        JAGE_CHECK(p::commit_static_blocks(w, std::span<p::PreparedBlock>(&blk, 1), err) && err.empty());
        const double commit_us = static_cast<double>(jage::platform::thread_cpu_ns() - c0) / 1000.0;
        const std::uint32_t edges = p::stats(w).welded_edges;
        const std::uint32_t c0_id[1] = {0};
        c0 = jage::platform::thread_cpu_ns();
        JAGE_CHECK(p::remove_static_blocks(w, c0_id) == 1);
        const double remove_us = static_cast<double>(jage::platform::thread_cpu_ns() - c0) / 1000.0;
        std::printf("two overlapping groups (2x1000 records, %u edges): prepare %.1f us, commit %.1f us, remove %.1f us\n", edges, prep_us, commit_us, remove_us);
        JAGE_CHECK(edges > 0 && p::stats(w).welded_edges == 0);
        p::release(w);
    }
}

// Three neighbours weld one edge of the host: length and depth decide their order, in either record order.
JAGE_TEST(seams, welded_edge_order_breaks_ties_by_length_and_depth) {
    p::detail::WeldedEdge base{};
    base.start[0] = 4.0f;
    base.dir[2] = 1.0f;
    base.a[1] = 1.0f;
    base.b[0] = 1.0f;
    base.sub = 7;
    base.other = 12;
    base.length = 2.0f;
    base.depth = 1.0f;
    p::detail::WeldedEdge longer = base;
    longer.length = 4.0f;
    p::detail::WeldedEdge deeper = longer;
    deeper.depth = 1.5f;
    JAGE_CHECK(p::detail::welded_edge_less(base, longer) && !p::detail::welded_edge_less(longer, base));
    JAGE_CHECK(p::detail::welded_edge_less(longer, deeper) && !p::detail::welded_edge_less(deeper, longer));

    const p::StaticRecord host = box_record(1, {2.0f, -0.5f, 2.0f}, {4.0f, 1.0f, 4.0f});
    const p::StaticRecord n_short = box_record(2, {4.5f, -0.5f, 1.0f}, {1.0f, 1.0f, 2.0f});
    const p::StaticRecord n_shallow = box_record(3, {5.0f, -0.25f, 2.0f}, {2.0f, 0.5f, 4.0f});
    const p::StaticRecord n_full = box_record(4, {5.5f, -0.5f, 2.0f}, {3.0f, 1.0f, 4.0f});
    std::vector<p::StaticRecord> orders[2] = {{host, n_full, n_shallow, n_short}, {host, n_short, n_full, n_shallow}};
    for (std::vector<p::StaticRecord>& order : orders)
        for (std::size_t i = 0; i < order.size(); ++i) order[i].stable_id = i + 1;
    std::vector<p::detail::WeldedEdge> matching[2];
    for (int k = 0; k < 2; ++k) {
        p::StaticBlockDesc bd;
        bd.chunk = 0;
        bd.records = orders[k];
        p::PreparedBlock blk;
        std::string err;
        JAGE_CHECK(p::prepare_static_block(bd, blk, err) && err.empty());
        e::World w;
        p::link_physics_components();
        JAGE_CHECK(p::reserve_static_blocks(w, 2, 4, err) && err.empty());
        JAGE_CHECK(p::commit_static_blocks(w, std::span<p::PreparedBlock>(&blk, 1), err) && err.empty());
        const std::vector<p::detail::WeldedEdge> edges = p::detail::welded_edges_of_block(w, 0, 0);
        JAGE_CHECK(!edges.empty());
        JAGE_CHECK(std::is_sorted(edges.begin(), edges.end(), p::detail::welded_edge_less));
        float min_x = 1e9f;
        for (const p::detail::WeldedEdge& we : edges)
            if (std::fabs(we.a[1] - 1.0f) < 1e-4f && std::fabs(we.b[0] - 1.0f) < 1e-4f) min_x = std::min(min_x, we.start[0]);
        for (const p::detail::WeldedEdge& we : edges)
            if (std::fabs(we.a[1] - 1.0f) < 1e-4f && std::fabs(we.b[0] - 1.0f) < 1e-4f && std::fabs(we.start[0] - min_x) < 1e-3f)
                matching[k].push_back(we);
        p::release(w);
    }
    JAGE_CHECK(matching[0].size() == 3 && matching[1].size() == 3);
    if (matching[0].size() == 3 && matching[1].size() == 3) {
        for (int k = 0; k < 2; ++k) {
            JAGE_CHECK(matching[k][0].sub == matching[k][1].sub && matching[k][1].sub == matching[k][2].sub);
            JAGE_CHECK(std::fabs(matching[k][0].length - 2.0f) < 1e-3f && std::fabs(matching[k][0].depth - 1.0f) < 1e-3f);
            JAGE_CHECK(std::fabs(matching[k][1].length - 4.0f) < 1e-3f && std::fabs(matching[k][1].depth - 0.5f) < 1e-3f);
            JAGE_CHECK(std::fabs(matching[k][2].length - 4.0f) < 1e-3f && std::fabs(matching[k][2].depth - 1.0f) < 1e-3f);
        }
        for (std::size_t i = 0; i < 3; ++i) {
            JAGE_CHECK(std::fabs(matching[0][i].length - matching[1][i].length) < 1e-5f);
            JAGE_CHECK(std::fabs(matching[0][i].depth - matching[1][i].depth) < 1e-5f);
        }
    }
}

// The reservation covers the weld table of the whole block id range, so a commit does not grow it.
JAGE_TEST(seams, reserve_static_blocks_reserves_weld_table_bodies) {
    e::World w;
    p::link_physics_components();
    std::string err;
    JAGE_CHECK(p::reserve_static_blocks(w, 20, 4, err) && err.empty());
    const std::size_t cap_before = p::detail::weld_bodies_capacity(w);
    JAGE_CHECK(cap_before >= 100);
    std::vector<p::StaticRecord> recs = {box_record(1, {2.5f, -0.5f, 0}, {5, 1, 3}), box_record(2, {7.5f, -0.5f, 0}, {5, 1, 3})};
    p::StaticBlockDesc bd;
    bd.chunk = 19;
    bd.records = recs;
    p::PreparedBlock blk;
    JAGE_CHECK(p::prepare_static_block(bd, blk, err) && err.empty());
    JAGE_CHECK(p::commit_static_blocks(w, std::span<p::PreparedBlock>(&blk, 1), err) && err.empty());
    JAGE_CHECK(p::stats(w).welded_edges > 0);
    JAGE_CHECK(p::detail::weld_bodies_capacity(w) == cap_before);
    p::release(w);
}
