// The script ABI of CSG (manual 34, "C#"): CsgBody operations, reset, the system step, events and state.
#include <cstdio>
#include <cstring>

#include "jage/csg/body.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/text_output.hpp"

namespace jage::csg {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

std::uint32_t answer(const Value& v, scripting::TextOutput out) {
    const std::string text = core::json::write(v);
    return out.copy(text);
}
std::string hex(std::uint64_t v) { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v)); return b; }
ecs::World* world_of(JageWorld* w) { return w != nullptr ? &scripting::world_of(w) : nullptr; }

std::uint32_t csg_carve(JageWorld* world, std::uint64_t body, std::uint32_t op, std::uint32_t kind, float sx, float sy, float sz, std::uint32_t segments, std::uint64_t mesh, const float* pose) {
    ecs::World* w = world_of(world);
    if (w == nullptr || pose == nullptr || op > 2 || kind > 4) return 0;
    CsgShape shape;
    shape.kind = static_cast<CsgShapeKind>(kind);
    shape.size = {sx, sy, sz};
    shape.segments = segments;
    shape.mesh.id = mesh;
    const CsgPose p{{pose[0], pose[1], pose[2]}, {pose[3], pose[4], pose[5]}, {pose[6], pose[7], pose[8]}, {pose[9], pose[10], pose[11]}};
    return carve(*w, ecs::Entity::from_id(body), static_cast<CsgOp>(op), shape, pose_matrix(p));
}

std::int32_t csg_reset(JageWorld* world, std::uint64_t body) {
    ecs::World* w = world_of(world);
    if (w == nullptr || !w->has<CsgBody>(ecs::Entity::from_id(body))) return 0;
    reset(*w, ecs::Entity::from_id(body));
    return 1;
}

void csg_update(JageWorld* world, std::int32_t wait) { if (ecs::World* w = world_of(world)) update(*w, wait != 0); }

std::uint32_t csg_events(scripting::TextOutput out, JageWorld* world) {
    ecs::World* w = world_of(world);
    Array list;
    if (w != nullptr)
        for (const BodyEvent& e : take_events(*w)) {
            const char* kind = e.kind == BodyEvent::Kind::Carved ? "carved" : e.kind == BodyEvent::Kind::Emptied ? "emptied" : "split";
            list.emplace_back(Value(Object{{"kind", Value(kind)}, {"body", Value(hex(e.body.id()))}, {"sequence", Value(static_cast<std::int64_t>(e.sequence))}, {"op", Value(static_cast<std::int64_t>(e.op))},
                                           {"volume", Value(static_cast<double>(e.volume))}, {"removed", Value(static_cast<double>(e.removed))}, {"parts", Value(static_cast<std::int64_t>(e.parts))}}));
        }
    return answer(Value(std::move(list)), out);
}

std::uint32_t csg_state(scripting::TextOutput out, JageWorld* world, std::uint64_t body) {
    ecs::World* w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(body);
    const CsgBody* b = w != nullptr ? w->get_read<CsgBody>(e) : nullptr;
    if (b == nullptr) return answer(Value(Object{{"ok", Value(false)}, {"error", Value("not a CsgBody")}}), out);
    const Mesh* m = body_mesh(*w, e);
    const ColliderShapes* c = body_collider(*w, e);
    return answer(Value(Object{{"ok", Value(true)}, {"sequence", Value(static_cast<std::int64_t>(b->sequence))}, {"volume", Value(static_cast<double>(b->volume))}, {"mass", Value(static_cast<double>(b->mass))},
                               {"parts", Value(static_cast<std::int64_t>(b->parts))}, {"triangles", Value(static_cast<std::int64_t>(m != nullptr ? m->triangle_count() : 0))}, {"hash", Value(hex(result_hash(*w, e)))},
                               {"collider", Value(c == nullptr ? "none" : c->mode == CsgColliderMode::Exact ? "exact" : c->mode == CsgColliderMode::Convex ? "convex" : "keep")},
                               {"collider_triangles", Value(static_cast<std::int64_t>(c != nullptr ? c->indices.size() / 3 : 0))}, {"collider_hulls", Value(static_cast<std::int64_t>(c != nullptr ? c->hulls.size() : 0))}}),
                  out);
}

void fill(JageApi& t) {
    t.csg_carve = &csg_carve;
    t.csg_reset = &csg_reset;
    t.csg_update = &csg_update;
    t.csg_events = &scripting::TextCalls<&csg_events>::copy;
    t.csg_events_snapshot = &scripting::TextCalls<&csg_events>::snapshot;
    t.csg_state = &scripting::TextCalls<&csg_state>::copy;
    t.csg_state_snapshot = &scripting::TextCalls<&csg_state>::snapshot;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace
}  // namespace jage::csg
