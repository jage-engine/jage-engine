// Transform constraints (manual chapter 32, "Transform constraints"): one test per kind and rule.
#include <cmath>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/components.hpp"
#include "jage/animation/constraint.hpp"
#include "jage/animation/system.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace sc = jage::scene;
namespace j = jage::core::json;
using jage::schema::Quat;
using jage::schema::Vec3;

namespace {

constexpr float kPi = 3.14159265f;

bool near(Vec3 a, Vec3 b, float eps = 1e-4f) {
    const bool ok = std::abs(a.x - b.x) <= eps && std::abs(a.y - b.y) <= eps && std::abs(a.z - b.z) <= eps;
    if (!ok) std::printf("    (%.5f %.5f %.5f) against (%.5f %.5f %.5f)\n", static_cast<double>(a.x), static_cast<double>(a.y), static_cast<double>(a.z), static_cast<double>(b.x), static_cast<double>(b.y), static_cast<double>(b.z));
    return ok;
}
bool same_rotation(Quat a, Quat b, float eps = 1e-4f) {
    const float d = std::abs(an::qdot(an::qnormalize(a), an::qnormalize(b)));
    if (d < 1 - eps) std::printf("    rotations %.6f apart\n", static_cast<double>(1 - d));
    return d >= 1 - eps;
}
Quat yaw(float degrees) { return an::qaxis_angle({0, 1, 0}, degrees * kPi / 180); }

ecs::Entity placed(ecs::World& w, Vec3 at, Quat r = {}) {
    const ecs::Entity e = w.create<sc::Transform>();
    sc::Transform* t = w.get<sc::Transform>(e);
    t->position = at;
    t->rotation = r;
    return e;
}
an::TransformConstraint& constrain(ecs::World& w, ecs::Entity e, an::ConstraintKind kind, std::initializer_list<std::pair<ecs::Entity, float>> sources) {
    (void)w.add(e, ecs::type_id<an::TransformConstraint>());
    an::TransformConstraint& c = *w.get<an::TransformConstraint>(e);
    c.kind = kind;
    for (const auto& [s, weight] : sources) { an::ConstraintSource cs; cs.entity.id = s.id(); cs.weight = weight; c.sources.push_back(cs); }
    return c;
}
// the world placement the frame shows for e
an::Bone shown(ecs::World& w, ecs::Entity e) {
    sc::TransformSystem transforms;
    (void)transforms.update(w);
    an::present_world(w, 1, 1.0f / 60.0f);
    const an::Presented p = an::presented(w);
    if (p.worlds != nullptr) if (const auto it = p.worlds->find(e.id()); it != p.worlds->end()) return an::bone_of(it->second);
    return an::bone_of(sc::world_of(w, e));
}

}  // namespace

JAGE_TEST(constraints, a_position_constraint_blends_its_sources_by_weight_adds_its_offset_and_keeps_locked_axes) {
    an::reset_system();
    ecs::World w;
    const ecs::Entity a = placed(w, {2, 0, 0}), b = placed(w, {0, 4, 0}), e = placed(w, {9, 9, 9});
    an::TransformConstraint& c = constrain(w, e, an::ConstraintKind::Position, {{a, 1.0f}, {b, 3.0f}});
    c.position_offset = {0, 0, 1};
    JAGE_CHECK(near(shown(w, e).t, {0.5f, 3, 1}));
    w.get<an::TransformConstraint>(e)->axes = 5;  // x and z
    JAGE_CHECK(near(shown(w, e).t, {0.5f, 9, 1}));
    w.get<an::TransformConstraint>(e)->axes = 7;
    w.get<an::TransformConstraint>(e)->weight = 0.5f;
    JAGE_CHECK(near(shown(w, e).t, {4.75f, 6, 5}));
    // sources weighing less than one in sum blend towards the entity's own place by that sum
    w.get<an::TransformConstraint>(e)->weight = 1;
    w.get<an::TransformConstraint>(e)->sources[0].weight = 0.25f;
    w.get<an::TransformConstraint>(e)->sources[1].weight = 0.25f;
    JAGE_CHECK(near(shown(w, e).t, {(9 + 1) * 0.5f, (9 + 2) * 0.5f, (9 + 1) * 0.5f}));
    w.get<an::TransformConstraint>(e)->active = false;
    JAGE_CHECK(near(shown(w, e).t, {9, 9, 9}));
}

JAGE_TEST(constraints, a_rotation_constraint_blends_its_sources_and_keeps_the_locked_euler_axes) {
    an::reset_system();
    ecs::World w;
    const ecs::Entity a = placed(w, {}, yaw(90)), b = placed(w, {}, yaw(0));
    const ecs::Entity e = placed(w, {1, 2, 3}, an::qaxis_angle({1, 0, 0}, 30 * kPi / 180));
    an::TransformConstraint& c = constrain(w, e, an::ConstraintKind::Rotation, {{a, 1.0f}, {b, 1.0f}});
    c.rotation_offset = yaw(10);
    const an::Bone both = shown(w, e);
    JAGE_CHECK(same_rotation(both.r, yaw(55)) && near(both.t, {1, 2, 3}));
    w.get<an::TransformConstraint>(e)->rotation_axes = 2;  // y: the pitch of 30 degrees stays
    const Vec3 euler = an::euler_zxy(shown(w, e).r);
    JAGE_CHECK(near(euler, {30 * kPi / 180, 55 * kPi / 180, 0}));
    JAGE_CHECK(same_rotation(an::from_euler_zxy(an::euler_zxy(yaw(55))), yaw(55)));
}

JAGE_TEST(constraints, an_aim_constraint_points_its_aim_axis_at_the_sources_and_its_up_axis_towards_the_up_object) {
    an::reset_system();
    ecs::World w;
    const ecs::Entity a = placed(w, {4, 0, 0}), b = placed(w, {4, 2, 0}), up = placed(w, {0, 0, 7}), e = placed(w, {});
    an::TransformConstraint& c = constrain(w, e, an::ConstraintKind::Aim, {{a, 1.0f}, {b, 1.0f}});
    c.aim_axis = {1, 0, 0};
    c.up_axis = {0, 1, 0};
    c.up = an::ConstraintUp::Object;
    c.up_object.id = up.id();
    const an::Bone r = shown(w, e);
    const Vec3 dir = an::normalize(Vec3{4, 1, 0});
    JAGE_CHECK(near(an::qrotate(r.r, {1, 0, 0}), dir));
    JAGE_CHECK(near(an::qrotate(r.r, {0, 1, 0}), {0, 0, 1}));
    // world up instead of the object: the up axis stays in the vertical plane through the aim
    w.get<an::TransformConstraint>(e)->up = an::ConstraintUp::Vector;
    const Vec3 u = an::qrotate(shown(w, e).r, {0, 1, 0});
    JAGE_CHECK(std::abs(u.z) < 1e-4f && u.y > 0.9f);
}

JAGE_TEST(constraints, a_look_at_constraint_turns_z_to_the_target_with_y_up_and_its_roll) {
    an::reset_system();
    ecs::World w;
    const ecs::Entity t = placed(w, {6, 0, 0}), e = placed(w, {1, 0, 0});
    an::TransformConstraint& c = constrain(w, e, an::ConstraintKind::LookAt, {{t, 1.0f}});
    c.aim_axis = {0, 1, 0};  // ignored by LookAt
    an::Bone r = shown(w, e);
    JAGE_CHECK(near(an::qrotate(r.r, {0, 0, 1}), {1, 0, 0}) && near(an::qrotate(r.r, {0, 1, 0}), {0, 1, 0}));
    w.get<an::TransformConstraint>(e)->roll = 90;
    r = shown(w, e);
    JAGE_CHECK(near(an::qrotate(r.r, {0, 0, 1}), {1, 0, 0}) && near(an::qrotate(r.r, {0, 1, 0}), {0, 0, 1}));
}

JAGE_TEST(constraints, a_parent_constraint_carries_its_entity_and_children_by_each_sources_offset) {
    an::reset_system();
    ecs::World w;
    const ecs::Entity a = placed(w, {1, 0, 0}, yaw(90)), b = placed(w, {-1, 0, 0});
    const ecs::Entity e = placed(w, {}), child = placed(w, {0, 1, 0});
    JAGE_CHECK(ecs::set_parent(w, child, e));
    an::TransformConstraint& c = constrain(w, e, an::ConstraintKind::Parent, {{a, 1.0f}});
    c.sources[0].position_offset = {0, 0, 2};
    an::Bone r = shown(w, e);
    JAGE_CHECK(near(r.t, {3, 0, 0}) && same_rotation(r.r, yaw(90)));
    JAGE_CHECK(near(shown(w, child).t, {3, 1, 0}));
    an::ConstraintSource second;
    second.entity.id = b.id();
    second.position_offset = {0, 0, 2};
    w.get<an::TransformConstraint>(e)->sources.push_back(second);
    r = shown(w, e);
    JAGE_CHECK(near(r.t, {1, 0, 1}) && same_rotation(r.r, yaw(45)));
    // translation axes and rotation axes lock apart
    w.get<an::TransformConstraint>(e)->axes = 0;
    r = shown(w, e);
    JAGE_CHECK(near(r.t, {0, 0, 0}) && same_rotation(r.r, yaw(45)));
}

// Bug the order fixes: a constraint read its source's placement before the source's own constraint placed it.
JAGE_TEST(constraints, a_constraint_on_a_constrained_source_places_after_it_whatever_the_entity_order) {
    an::reset_system();
    ecs::World w;
    const ecs::Entity last = placed(w, {}), middle = placed(w, {}), first = placed(w, {5, 6, 7});
    (void)constrain(w, last, an::ConstraintKind::Position, {{middle, 1.0f}});
    (void)constrain(w, middle, an::ConstraintKind::Position, {{first, 1.0f}});
    JAGE_CHECK(last.id() < middle.id());
    JAGE_CHECK(near(shown(w, last).t, {5, 6, 7}));
    // a cycle places each once and keeps the frame going
    (void)constrain(w, first, an::ConstraintKind::Position, {{last, 1.0f}});
    (void)shown(w, last);
    JAGE_CHECK(an::stats().constraints == 3);
}

// The up object's ancestors count as the sources' do: an up object below a constrained parent is read after that parent places.
JAGE_TEST(constraints, an_aim_reads_its_up_object_after_the_constraint_of_the_up_objects_parent) {
    an::reset_system();
    ecs::World w;
    const ecs::Entity e = placed(w, {}), target = placed(w, {4, 0, 0}), anchor = placed(w, {0, 0, 7});
    const ecs::Entity parent = placed(w, {0, 5, 0}), up = placed(w, {});
    JAGE_CHECK(ecs::set_parent(w, up, parent) && e.id() < parent.id());
    (void)constrain(w, parent, an::ConstraintKind::Position, {{anchor, 1.0f}});
    an::TransformConstraint& c = constrain(w, e, an::ConstraintKind::Aim, {{target, 1.0f}});
    c.aim_axis = {1, 0, 0};
    c.up = an::ConstraintUp::Object;
    c.up_object.id = up.id();
    JAGE_CHECK(near(an::qrotate(shown(w, e).r, {0, 1, 0}), {0, 0, 1}));
}

// A cycle warns once, naming its entities, and again only when the cycles change.
JAGE_TEST(constraints, a_constraint_cycle_warns_once_naming_its_entities) {
    an::reset_system();
    struct Seen { int cycles = 0; std::string last; } seen;
    jage::core::set_diagnostic_listener([](const jage::core::Diagnostic& d, void* user, void*) {
        auto* s = static_cast<Seen*>(user);
        if (d.severity == jage::core::Severity::Warning && d.message.find("cycle") != std::string_view::npos) { ++s->cycles; s->last = std::string(d.message); }
    }, &seen, nullptr);
    ecs::World w;
    const ecs::Entity a = placed(w, {1, 0, 0}), b = placed(w, {2, 0, 0}), c = placed(w, {3, 0, 0});
    for (const auto& [e, name] : {std::pair{a, "Turret"}, std::pair{b, "Barrel"}}) {
        (void)w.add(e, ecs::type_id<sc::EntityName>());
        w.get<sc::EntityName>(e)->name = jage::schema::intern(name);
    }
    (void)constrain(w, a, an::ConstraintKind::Position, {{b, 1.0f}});
    (void)constrain(w, b, an::ConstraintKind::Position, {{a, 1.0f}});
    (void)constrain(w, c, an::ConstraintKind::Position, {{a, 1.0f}});
    for (int k = 0; k < 3; ++k) (void)shown(w, c);
    std::printf("    %s\n", seen.last.c_str());
    JAGE_CHECK(seen.cycles == 1 && seen.last.find("Turret") != std::string::npos && seen.last.find("Barrel") != std::string::npos);
    JAGE_CHECK(an::stats().constraints == 3);
    // broken, the cycle says nothing; closed again it warns again
    w.get<an::TransformConstraint>(b)->sources.clear();
    for (int k = 0; k < 2; ++k) (void)shown(w, c);
    JAGE_CHECK(seen.cycles == 1);
    an::ConstraintSource back;
    back.entity.id = a.id();
    w.get<an::TransformConstraint>(b)->sources.push_back(back);
    (void)shown(w, c);
    JAGE_CHECK(seen.cycles == 2);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
}

JAGE_TEST(constraints, activation_keeps_the_entity_in_place_and_zero_clears_the_offsets) {
    const an::Bone self{{1, 2, 3}, an::qaxis_angle(an::normalize(Vec3{1, 1, 0}), 0.7f), {1, 1, 1}};
    const an::Bone s0{{4, 0, 0}, yaw(90), {1, 1, 1}}, s1{{0, -3, 1}, an::qaxis_angle({1, 0, 0}, 0.4f), {1, 1, 1}};
    const an::Bone* srcs[2] = {&s0, &s1};
    const an::ConstraintInputs in{self, std::span<const an::Bone* const>(srcs, 2), nullptr};
    for (const an::ConstraintKind kind : {an::ConstraintKind::Position, an::ConstraintKind::Rotation, an::ConstraintKind::Aim, an::ConstraintKind::Parent, an::ConstraintKind::LookAt}) {
        an::TransformConstraint c;
        c.kind = kind;
        an::ConstraintSource cs;
        cs.weight = 1;
        c.sources.push_back(cs);
        cs.weight = 0.5f;
        c.sources.push_back(cs);
        const an::TransformConstraint on = an::constraint_activated(c, in);
        an::Bone out;
        JAGE_CHECK(an::constraint_place(on, in, out));
        JAGE_CHECK(near(out.t, self.t) && same_rotation(out.r, self.r));
        const an::TransformConstraint zero = an::constraint_zeroed(on);
        JAGE_CHECK(near(zero.position_offset, {}) && same_rotation(zero.rotation_offset, {}) && near(zero.sources[0].position_offset, {}));
    }
}

JAGE_TEST(constraints, a_version_1_constraint_reads_as_one_source_and_a_parent_keeps_its_offsets_on_it) {
    const jage::schema::Type* type = jage::schema::find_type("TransformConstraint");
    JAGE_CHECK(type != nullptr && type->version == 2);
    if (type == nullptr) return;
    for (const char* kind : {"Parent", "Position"}) {
        j::Value v{j::Object{}};
        v.set("$v", j::Value(1));
        v.set("kind", j::Value(kind));
        v.set("source", j::Value("42"));
        v.set("weight", j::Value(0.5));
        v.set("position_offset", j::Value(j::Array{j::Value(1.0), j::Value(2.0), j::Value(3.0)}));
        an::TransformConstraint c;
        std::vector<jage::schema::Issue> issues;
        JAGE_CHECK(jage::schema::from_json(*type, v, &c, issues));
        for (const jage::schema::Issue& i : issues) std::printf("    %s: %s\n", i.field.c_str(), i.message.c_str());
        JAGE_CHECK(c.sources.size() == 1 && c.sources[0].entity.id == 42 && c.sources[0].weight == 1 && c.weight == 0.5f);
        const bool parent = std::string_view(kind) == "Parent";
        JAGE_CHECK(near(c.sources[0].position_offset, parent ? Vec3{1, 2, 3} : Vec3{}) && near(c.position_offset, parent ? Vec3{} : Vec3{1, 2, 3}));
    }
    // the new form without a version stamp (a hand-written value) keeps its sources
    j::Value v{j::Object{}};
    j::Object one;
    one.emplace_back("entity", j::Value("7"));
    v.set("sources", j::Value(j::Array{j::Value(std::move(one))}));
    an::TransformConstraint c;
    std::vector<jage::schema::Issue> issues;
    JAGE_CHECK(jage::schema::from_json(*type, v, &c, issues) && c.sources.size() == 1 && c.sources[0].entity.id == 7);
}
