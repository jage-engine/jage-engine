#include "why_fields.hpp"

#include <algorithm>
#include <cmath>

#include "collider_check.hpp"
#include "jage/physics/physics.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor::why {
namespace {
void clock_state(WhyQuery& q) {
    if (!q.session.playing())
        q.cause("play.stopped", "Play", q.name() + " stands still because Play is stopped.", "Play", "play.start");
    else if (q.session.paused())
        q.cause("play.paused", "Play", q.name() + " stands still because Play is paused.", "Resume", "play.pause", Value(Object{{"paused", Value(false)}}));
}

void movement(WhyQuery& q) {
    const Value body = q.component("RigidBody");
    const auto id = q.object.id;
    if (!present(body)) {
        if (!present(q.component("NavAgent")) && !present(q.component("CharacterMotor")) && !present(q.component("Animator")))
            q.cause("body.missing", "Rigid Body", q.name() + " has no Rigid Body for physics to move. Adding one also fits a Collider if needed.",
                    "Add Rigid Body", "physics.body.add", Value(Object{{"id", Value(id.str())}}));
        return;
    }
    if (text(body, "motion") == "Static")
        q.change("body.static", "RigidBody", "motion", Value("Dynamic"), q.name() + " cannot move because Motion is set to Static.", "Make Dynamic");
    const Value joint = q.component("Joint");
    if (text(joint, "kind") == "Fixed" && none(text(joint, "body_a")) && none(text(joint, "body_b")))
        q.cause("joint.fixed", "Kind", q.name() + " is held on all axes by a Fixed joint. Removing it also frees rotation.", "Remove Joint",
                "component.remove", Value(Object{{"id", Value(id.str())}, {"type", Value("Joint")}}));
    const auto constraint = q.component("TransformConstraint");
    const auto kind = text(constraint, "kind");
    const auto* sources = constraint.find("sources");
    if ((kind == "Position" || kind == "Parent") && flag(constraint, "active", true) && number(constraint, "weight", 1) == 1 &&
        number(constraint, "axes", 7) == 7 && sources && sources->type() == Type::Array && !sources->as_array().empty())
        q.change("body.axes", "TransformConstraint", "axes", Value(0), q.name() + " has all three position axes held by its Transform Constraint. Clearing Axes frees them.", "Clear Axes");
    if (!q.session.playing()) return;
    const auto live = q.session.play_entity(id);
    const auto* row = q.session.world()->get_read<physics::RigidBody>(live);
    if (!row) return;
    if (row->sleeping)
        q.change("body.asleep", "RigidBody", "allow_sleep", Value(false), q.name() + " is asleep. Turning off Allow Sleep keeps it awake even at rest.", "Turn Off Allow Sleep");
    const auto v = row->linear_velocity;
    const double speed = std::sqrt(static_cast<double>(v.x) * static_cast<double>(v.x) + static_cast<double>(v.y) * static_cast<double>(v.y) + static_cast<double>(v.z) * static_cast<double>(v.z));
    q.proof = Value(Object{{"speed", Value(speed)}, {"sleeping", Value(row->sleeping)}});
    if (speed > 0) q.observed = q.name() + " is moving at " + std::to_string(speed) + " metres per second.";
    else if (q.findings.empty()) q.observed = q.name() + " is at rest. Linear Velocity was zero at the last step. No movement block was found.";
}

void collision(WhyQuery& q) {
    const Value collider = q.component("Collider");
    const auto id = q.object.id;
    if (!present(collider)) {
        for (const auto child : q.object.children) {
            const auto* e = q.doc.find(child);
            if (e && present(q.component(*e, "Collider")) && !present(q.component(*e, "RigidBody"))) {
                q.observed = q.name() + " has a Collider on " + e->name + ".";
                return;
            }
        }
        q.cause("collider.missing", "Collider", q.name() + " has no Collider to stop other objects.", "Add Collider", "physics.collider.add",
                Value(Object{{"id", Value(id.str())}}));
        return;
    }
    bool pending = false;
    const auto error = shown_collider_issue(q.session, collider, &pending);
    if (pending)
        q.pending("collider.loading", "Mesh", q.name() + " is still loading its collision Mesh.");
    else if (!error.empty())
        q.cause("collider.triangles", "Mesh", q.name() + " has no usable collision triangles in its Mesh. A Box replaces the shape.",
                "Use Box", "physics.collider.add", Value(Object{{"id", Value(id.str())}, {"shape", Value("Box")}}));
    if (flag(collider, "trigger"))
        q.change("collider.trigger", "Collider", "trigger", Value(false), q.name() + " lets things through because Trigger is on. Turning it off also stops trigger events.", "Turn Off Trigger");
    const auto mask = [](const Value& shape) { return static_cast<unsigned>(std::clamp(number(shape, "collides_with", 65535), 0.0, 65535.0)); };
    if (q.other) {
        const auto other = q.component(*q.other, "Collider");
        if (!present(other)) {
            q.cause("collider.other", "Collider", q.other->name + " has no Collider to meet " + q.name() + ".", "Add Collider", "physics.collider.add",
                    Value(Object{{"id", Value(q.other->id.str())}}));
            return;
        }
        const auto check = [&](const scene::Entity& a, const Value& first, const scene::Entity& b, const Value& second) {
            const auto bit = 1u << static_cast<unsigned>(std::clamp(number(second, "layer"), 0.0, 15.0));
            if ((mask(first) & bit) == 0)
                q.change("collider.layers", "Collider", "collides_with", Value(static_cast<int>(mask(first) | bit)),
                         a.name + " leaves out the layer of " + b.name + " in Collides With. Allowing it includes the whole layer.", "Allow Layer", a.id);
        };
        check(q.object, collider, *q.other, other);
        check(*q.other, other, q.object, collider);
    } else if (!mask(collider)) {
        q.change("collider.layers", "Collider", "collides_with", Value(65535), q.name() + " has every layer turned off in Collides With.", "Allow All Layers");
    }
    if (q.session.playing()) {
        const auto state = physics::body_state(*q.session.world(), q.session.play_entity(id));
        if (state.exists) q.observed = q.name() + " has a body in the last physics step and its Collider allows contact.";
        else if (q.findings.empty()) q.pending("collider.step", "Collider", q.name() + " has no body in the last physics step yet.");
    } else q.observed = q.name() + " has a solid Collider. Play is stopped, so there is no contact to inspect.";
}

JAGE_REGISTER(object_check_registry, ObjectCheck{"move", "20.clock", &clock_state});
JAGE_REGISTER(object_check_registry, ObjectCheck{"move", "40.body", &movement});
JAGE_REGISTER(object_check_registry, ObjectCheck{"collide", "10.collider", &collision});
}  // namespace
}  // namespace jage::editor::why
