// Physics in the editor (manual 35, "Editor"): bodies and fitted colliders as undoable document edits, a drop that settles
// entities in a bake world and writes their poses back, ray queries and a summary; each one is a `jage edit` and MCP command.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "brush_box.hpp"
#include "collider_check.hpp"
#include "document_world.hpp"
#include "held_prefabs.hpp"
#include "jage/animation/traversal.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/helpers.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/group_impostor.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/space.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
namespace ph = jage::physics;

constexpr std::string_view kShapes[] = {"Box", "Sphere", "Capsule", "Cylinder", "Convex", "Mesh", "Heightfield", "Csg"};

bool read_v(const Value* v, double* out, std::size_t n) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() < n) return false;
    for (std::size_t i = 0; i < n; ++i) {
        if (!v->as_array()[i].is_number()) return false;
        out[i] = v->as_array()[i].as_double();
    }
    return true;
}
Value vec(double x, double y, double z) { return Value(Array{Value(x), Value(y), Value(z)}); }
Value vec(schema::Vec3 v) { return vec(static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)); }
scene::LocalId id_arg(Session& s, const CommandArgs& a) {
    const std::string v = a.str("id");
    return v.empty() || v == "primary" ? s.primary() : scene::LocalId::parse(v);
}
const Value* component(const scene::Entity& e, std::string_view type) {
    const auto it = e.components.find(std::string(type));
    return it != e.components.end() ? &it->second : nullptr;
}

// the box around what the entity and its children draw, in the entity's own space; false when nothing there has one
bool drawn_box(Session& s, const scene::Document& doc, scene::LocalId id, double lo[3], double hi[3]) {
    if (s.project() == nullptr || s.assets() == nullptr) return false;
    const PrefabsNow prefabs(s);
    scene::Document tree;
    std::vector<scene::Issue> issues;
    (void)scene::expand_entity(doc, id, prefabs.load, tree, issues);
    scene::Entity* root = tree.find(id);
    if (root == nullptr) return false;
    root->components.erase("AffineTransform");
    root->components.erase("WorldPosition");
    root->components.insert_or_assign("Transform", Value(Object{}));
    for (const scene::LocalId child : doc.subtree(id)) {
        if (child == id) continue;
        const scene::Entity& from = *doc.find(child);
        scene::Entity& to = tree.create(from.name, from.parent, child, from.stable);
        to.components = from.components;
        to.component_order = from.component_order;
        if (from.prefab != nullptr) to.prefab = std::make_unique<scene::PrefabInstance>(*from.prefab);
    }
    const renderer::Renderer* shown = scene_view(s).renderer();
    const auto lock = s.asset_lock();
    const renderer::MeshBox imported = renderer::database_mesh_boxes(*s.assets());
    const streaming::MeshBox box = [&](const scene::Document& in, const scene::Entity& e, double from[3], double to[3]) {
        if (component(e, "CsgBrush") != nullptr) return brush_box(in, e.id, from, to);
        const Value* drawn = component(e, "MeshRenderer");
        const Value* named = drawn != nullptr ? drawn->find("mesh") : nullptr;
        if (named == nullptr || named->type() != Type::String || named->as_string().size() != 16) return false;
        const std::uint64_t mesh = std::strtoull(named->as_string().c_str(), nullptr, 16);
        schema::Vec3 a{}, b{};
        // a mesh the Scene view draws is not read again
        if (mesh == 0 || !((shown != nullptr && shown->mesh_bounds(mesh, a, b)) || imported(mesh, a, b))) return false;
        from[0] = static_cast<double>(a.x); from[1] = static_cast<double>(a.y); from[2] = static_cast<double>(a.z);
        to[0] = static_cast<double>(b.x); to[1] = static_cast<double>(b.y); to[2] = static_cast<double>(b.z);
        return true;
    };
    streaming::PrefabSource source(*s.project(), prefabs.load);
    std::vector<streaming::Extent> parts;
    streaming::extents(tree, {}, source, prefabs.load, box, parts);
    bool any = false;
    for (const streaming::Extent& x : parts) {
        if (!x.mesh) continue;
        for (int i = 0; i < 3; ++i) {
            lo[i] = any ? std::min(lo[i], x.min[i]) : x.min[i];
            hi[i] = any ? std::max(hi[i], x.max[i]) : x.max[i];
        }
        any = true;
    }
    return any;
}

// the root of a greybox whose combine gives a collider: a Csg collider there is the greybox's own form
bool greybox_with_collider(const scene::Document& doc, const scene::Entity& e) {
    csg::CsgCombine combine;
    if (component(e, "CsgCombine") == nullptr || !csg::read_combine(doc, e.id, combine) || combine.collider == csg::CsgCollider::None) return false;
    const scene::Entity* up = e.parent.valid() ? doc.find(e.parent) : nullptr;
    return up == nullptr || (component(*up, "CsgCombine") == nullptr && component(*up, "CsgBrush") == nullptr);
}

// a collider that fits what the entity draws: a CSG brush, body or greybox as it is, else the box around its meshes; a unit box
// when it draws nothing and when `measure` is false
Value fitted_collider(Session& s, const scene::Document& doc, const scene::Entity& e, std::string shape, bool measure = true) {
    double size[3] = {1, 1, 1}, lo[3] = {}, hi[3] = {};
    std::string drawn;
    bool boxed = false, greybox = false;
    const bool primitive = shape.empty() || shape == "Box" || shape == "Sphere" || shape == "Capsule" || shape == "Cylinder";
    if (const Value* b = component(e, "CsgBrush")) {
        (void)read_v(b->find("size"), size, 3);
        if (const Value* kind = b->find("shape"); kind != nullptr && kind->type() == Type::String) drawn = kind->as_string();
    } else if (const Value* c = component(e, "CsgBody")) {
        if (const Value* src = c->find("source")) {
            (void)read_v(src->find("size"), size, 3);
            if (const Value* kind = src->find("kind"); kind != nullptr && kind->type() == Type::String) drawn = kind->as_string();
        }
    } else if (measure && shape.empty() && greybox_with_collider(doc, e)) {
        greybox = true;
    } else if (measure && primitive && drawn_box(s, doc, e.id, lo, hi)) {
        for (int i = 0; i < 3; ++i) size[i] = std::max(hi[i] - lo[i], 0.01);  // a flat mesh stops things too
        if (shape == "Capsule" || shape == "Cylinder") size[0] = size[2] = std::max(size[0], size[2]);
        if (shape == "Sphere") size[0] = size[1] = size[2] = std::max({size[0], size[1], size[2]});
        boxed = true;
    }
    if (shape.empty()) shape = drawn == "Sphere" || drawn == "Cylinder" ? drawn : greybox || component(e, "CsgBody") != nullptr ? "Csg" : "Box";
    Object fitted{{"shape", Value(shape)}, {"size", vec(size[0], size[1], size[2])}};
    if (boxed) fitted.emplace_back("center", vec((lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2));
    return Value(std::move(fitted));
}

bool known_shape(std::string_view s) { return std::find(std::begin(kShapes), std::end(kShapes), s) != std::end(kShapes); }

CommandResult body_add(Session& s, const CommandArgs& a) {
    const scene::LocalId id = id_arg(s, a);
    const scene::Entity* e = s.active()->doc->find(id);
    if (e == nullptr) return CommandResult::fail("no entity " + id.str());
    const std::string motion = a.str("motion", "Dynamic");
    if (motion != "Static" && motion != "Kinematic" && motion != "Dynamic") return CommandResult::fail("motion: Static, Kinematic or Dynamic, not '" + motion + "'");
    const std::string shape = a.str("shape");
    if (!shape.empty() && !known_shape(shape)) return CommandResult::fail("shape: Box, Sphere, Capsule, Cylinder, Convex, Mesh, Heightfield or Csg, not '" + shape + "'");
    Object body{{"motion", Value(motion)}, {"mass", Value(a.num("mass", 0))}};
    std::vector<scene::Command> batch{scene::cmd_set_component(id, "RigidBody", Value(std::move(body)))};
    const bool add_collider = component(*e, "Collider") == nullptr;
    if (add_collider) batch.push_back(scene::cmd_set_component(id, "Collider", fitted_collider(s, *s.active()->doc, *e, shape)));
    if (component(*e, "Transform") == nullptr) batch.push_back(scene::cmd_set_component(id, "Transform", Value(Object{})));
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)));
    if (!r.ok) return CommandResult::fail(r.reason);
    return CommandResult::success(Value(Object{{"id", Value(id.str())}, {"motion", Value(motion)}, {"collider_added", Value(add_collider)}}));
}

CommandResult collider_add(Session& s, const CommandArgs& a) {
    const scene::LocalId id = id_arg(s, a);
    const scene::Entity* e = s.active()->doc->find(id);
    if (e == nullptr) return CommandResult::fail("no entity " + id.str());
    const std::string shape = a.str("shape");
    if (!shape.empty() && !known_shape(shape)) return CommandResult::fail("shape: Box, Sphere, Capsule, Cylinder, Convex, Mesh, Heightfield or Csg, not '" + shape + "'");
    double v[3];
    const bool sized = read_v(a.get("size"), v, 3);
    Value c = fitted_collider(s, *s.active()->doc, *e, shape, !sized);
    if (sized) c.as_object().emplace_back("size", vec(v[0], v[1], v[2]));
    if (read_v(a.get("center"), v, 3)) c.as_object().emplace_back("center", vec(v[0], v[1], v[2]));
    if (a.get("trigger") != nullptr) c.as_object().emplace_back("trigger", Value(a.flag("trigger")));
    if (a.get("layer") != nullptr) c.as_object().emplace_back("layer", Value(std::clamp(a.num("layer"), 0.0, 15.0)));
    // the last value of a key wins: rebuild the object so each key appears once
    Object unique;
    for (const auto& [k, val] : c.as_object()) {
        const auto it = std::find_if(unique.begin(), unique.end(), [&](const auto& p) { return p.first == k; });
        if (it != unique.end()) it->second = val; else unique.emplace_back(k, val);
    }
    std::vector<scene::Command> batch{scene::cmd_set_component(id, "Collider", Value(unique))};
    if (component(*e, "Transform") == nullptr) batch.push_back(scene::cmd_set_component(id, "Transform", Value(Object{})));
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)));
    if (!r.ok) return CommandResult::fail(r.reason);
    return CommandResult::success(Value(Object{{"id", Value(id.str())}, {"collider", Value(std::move(unique))}}));
}

// Settles entities where gravity puts them: the rest of the scene holds still, the dropped ones fall and come to rest, and their
// poses go back to the document as one edit.
CommandResult drop(Session& s, const CommandArgs& a) {
    std::vector<scene::LocalId> ids;
    if (const Value* list = a.get("ids"); list != nullptr && list->type() == Type::Array)
        for (const Value& v : list->as_array()) if (v.type() == Type::String) ids.push_back(scene::LocalId::parse(v.as_string()));
    if (ids.empty()) ids = s.selection();
    if (ids.empty()) return CommandResult::fail("nothing to drop: select entities or pass ids");
    const double seconds = std::clamp(a.num("seconds", 3), 0.1, 60.0);
    const double hz = std::clamp(a.num("hz", 60), 10.0, 240.0);
    DocumentWorld bake;
    std::string error;
    if (!bake.build(s, error)) return CommandResult::fail(error);
    ecs::World& w = bake.world;
    std::vector<ecs::Entity> dropped;
    for (const scene::LocalId id : ids) {
        const auto it = bake.inst.entities.find(id);
        if (it == bake.inst.entities.end()) return CommandResult::fail("no entity " + id.str());
        dropped.push_back(it->second);
    }
    // everything else holds still: dynamic bodies that are not dropped become kinematic for the bake
    std::vector<ecs::Entity> others;
    {
        ecs::Query bodies(w, ecs::QueryDesc{{ecs::type_id<ph::RigidBody>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : bodies.chunks())
            for (std::uint32_t r = 0; r < v.count; ++r)
                if (std::find(dropped.begin(), dropped.end(), v.entities()[r]) == dropped.end()) others.push_back(v.entities()[r]);
    }
    for (const ecs::Entity e : others) w.get<ph::RigidBody>(e)->motion = ph::MotionType::Kinematic;
    for (std::size_t i = 0; i < dropped.size(); ++i) {
        const ecs::Entity e = dropped[i];
        if (!w.has<ph::RigidBody>(e)) w.add(e, ecs::type_id<ph::RigidBody>());
        w.get<ph::RigidBody>(e)->motion = ph::MotionType::Dynamic;
        // an entity without a collider of its own or below it drops as the collider it would get from physics.body.add
        const scene::Entity* de = bake.doc.find(ids[i]);
        const bool child_collider = de != nullptr && std::any_of(de->children.begin(), de->children.end(), [&](scene::LocalId c) { const scene::Entity* ce = bake.doc.find(c); return ce != nullptr && component(*ce, "Collider") != nullptr; });
        if (w.has<ph::Collider>(e) || child_collider || de == nullptr) continue;
        w.add(e, ecs::type_id<ph::Collider>());
        const Value fit = fitted_collider(s, bake.doc, *de, {});
        ph::Collider& c = *w.get<ph::Collider>(e);
        double size[3] = {1, 1, 1};
        (void)read_v(fit.find("size"), size, 3);
        c.size = {static_cast<float>(size[0]), static_cast<float>(size[1]), static_cast<float>(size[2])};
        double center[3] = {0, 0, 0};
        (void)read_v(fit.find("center"), center, 3);
        c.center = {static_cast<float>(center[0]), static_cast<float>(center[1]), static_cast<float>(center[2])};
        const std::string shape = fit.find("shape")->as_string();
        c.shape = shape == "Sphere" ? ph::ShapeKind::Sphere : shape == "Cylinder" ? ph::ShapeKind::Cylinder : shape == "Csg" ? ph::ShapeKind::Csg : ph::ShapeKind::Box;
    }
    ph::sync(w);
    const auto steps = static_cast<std::uint32_t>(seconds * hz);
    std::uint32_t ran = 0;
    for (; ran < steps; ++ran) {
        ph::step(w, static_cast<float>(1.0 / hz));
        const bool resting = std::all_of(dropped.begin(), dropped.end(), [&](ecs::Entity e) { return ph::body_state(w, e).sleeping; });
        if (resting && ran > 2) { ++ran; break; }
    }
    std::vector<scene::Command> batch;
    Array moved;
    for (std::size_t i = 0; i < dropped.size(); ++i) {
        const scene::Transform* t = w.get_read<scene::Transform>(dropped[i]);
        if (t == nullptr) continue;
        const Value position = vec(t->position);
        const Value rotation(Array{Value(static_cast<double>(t->rotation.x)), Value(static_cast<double>(t->rotation.y)), Value(static_cast<double>(t->rotation.z)), Value(static_cast<double>(t->rotation.w))});
        batch.push_back(scene::cmd_set_property(ids[i], "Transform", "position", position));
        batch.push_back(scene::cmd_set_property(ids[i], "Transform", "rotation", rotation));
        moved.emplace_back(Value(Object{{"id", Value(ids[i].str())}, {"position", position}, {"rotation", rotation}, {"resting", Value(ph::body_state(w, dropped[i]).sleeping)}}));
    }
    if (!batch.empty()) {
        const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)));
        if (!r.ok) return CommandResult::fail(r.reason);
    }
    return CommandResult::success(Value(Object{{"steps", Value(static_cast<std::int64_t>(ran))}, {"seconds", Value(static_cast<double>(ran) / hz)}, {"dropped", Value(std::move(moved))}}));
}

// The bake world the rays of one session share: built again when the session changed since (every edit, undo, open, save and project change moves its version)
struct RayWorld final : CommandState {
    std::uint64_t version = 0;
    const OpenDocument* doc = nullptr;
    std::unique_ptr<DocumentWorld> bake;
};

// the session's kept bake world, built again when the session changed; null with the error
DocumentWorld* ray_world(Session& s, bool& reused, std::string& error) {
    std::unique_ptr<CommandState>& slot = s.command_state("physics.raycast");
    if (slot == nullptr) slot = std::make_unique<RayWorld>();
    RayWorld& cache = static_cast<RayWorld&>(*slot);
    reused = cache.bake != nullptr && cache.doc == s.active() && cache.version == s.version();
    if (!reused) {
        cache.bake.reset();
        auto fresh = std::make_unique<DocumentWorld>();
        if (!fresh->build(s, error)) return nullptr;
        ph::sync(fresh->world);
        cache.bake = std::move(fresh);
        cache.doc = s.active();
        cache.version = s.version();
    }
    return cache.bake.get();
}
schema::Vec3 f3(const double* v) { return schema::Vec3{static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2])}; }

CommandResult raycast_cmd(Session& s, const CommandArgs& a) {
    double o[3], d[3];
    if (!read_v(a.get("origin"), o, 3) || !read_v(a.get("direction"), d, 3)) return CommandResult::fail("origin and direction: [x, y, z]");
    bool reused = false;
    std::string error;
    DocumentWorld* built = ray_world(s, reused, error);
    if (built == nullptr) return CommandResult::fail(error);
    DocumentWorld& bake = *built;
    ph::QueryFilter f;
    f.triggers = a.flag("triggers");
    f.plane_2d = a.flag("plane_2d");
    ph::Hit h;
    if (!ph::raycast(bake.world, f3(o), f3(d), static_cast<float>(a.num("distance", 1000)), h, f)) return CommandResult::success(Value(Object{{"hit", Value(false)}, {"world", Value(reused ? "reused" : "built")}}));
    return CommandResult::success(Value(Object{{"hit", Value(true)}, {"id", Value(bake.local(h.entity))}, {"body", Value(bake.local(h.body))}, {"distance", Value(static_cast<double>(h.distance))},
                                               {"point", vec(h.point)}, {"normal", vec(h.normal)}, {"world", Value(reused ? "reused" : "built")}}));
}

struct TraversalDraw final : CommandState {
    const OpenDocument* doc = nullptr;
    TraversalOverlay overlay;
};

// A traversal query (manual 32, "Traversal") from feet at `origin` looking along `direction` in the scene as physics sees it.
CommandResult traversal_query(Session& s, const CommandArgs& a) {
    namespace an = jage::animation;
    double o[3], d[3];
    if (!read_v(a.get("origin"), o, 3) || !read_v(a.get("direction"), d, 3)) return CommandResult::fail("origin (the feet) and direction: [x, y, z]");
    bool reused = false;
    std::string error;
    DocumentWorld* built = ray_world(s, reused, error);
    if (built == nullptr) return CommandResult::fail(error);
    DocumentWorld& bake = *built;
    an::Traversal settings;
    an::TraversalQuery q;
    if (const std::string id = a.str("id"); !id.empty()) {
        const scene::LocalId want = id == "primary" ? s.primary() : scene::LocalId::parse(id);
        const auto it = std::find_if(bake.local_of.begin(), bake.local_of.end(), [&](const auto& row) { return row.second == want; });
        const ecs::Entity e = it != bake.local_of.end() ? ecs::Entity::from_id(it->first) : ecs::Entity{};
        const an::Traversal* t = it != bake.local_of.end() ? bake.world.get_read<an::Traversal>(e) : nullptr;
        if (t == nullptr) return CommandResult::fail("no entity " + id + " with a Traversal");
        settings = *t;
        q = an::traversal_query(bake.world, e, settings, f3(d));
    }
    q.feet = f3(o);
    q.forward = f3(d);
    q.radius = static_cast<float>(a.num("radius", static_cast<double>(q.radius)));
    q.height = static_cast<float>(a.num("height", static_cast<double>(q.height)));
    const an::TraversalFind f = an::find_traversal(bake.world, settings, q);
    std::unique_ptr<CommandState>& slot = s.command_state("traversal.query");
    if (slot == nullptr) slot = std::make_unique<TraversalDraw>();
    TraversalDraw& draw = static_cast<TraversalDraw&>(*slot);
    draw.doc = s.active();
    draw.overlay.lines.clear();
    draw.overlay.refused = f.action == an::TraversalAction::None;
    an::traversal_lines(q, f, draw.overlay.lines);
    Array targets;
    for (std::uint32_t i = 0; i < f.target_count; ++i)
        targets.emplace_back(Object{{"name", Value(std::string(schema::intern_text(f.targets[i].name)))}, {"position", vec(f.targets[i].position)},
                                    {"rotation", Value(Array{Value(static_cast<double>(f.targets[i].rotation.x)), Value(static_cast<double>(f.targets[i].rotation.y)),
                                                             Value(static_cast<double>(f.targets[i].rotation.z)), Value(static_cast<double>(f.targets[i].rotation.w))})}});
    Object out{{"action", Value(std::string(an::traversal_action_name(f.action)))}, {"refusal", Value(std::string(an::traversal_refusal_name(f.refusal)))}, {"hit", Value(f.hit)}};
    if (f.hit) {
        out.emplace_back("obstacle", Value(bake.local(f.obstacle)));
        out.emplace_back("face_point", vec(f.face_point));
        out.emplace_back("face_normal", vec(f.face_normal));
        out.emplace_back("direction", vec(f.direction));
        out.emplace_back("height", Value(static_cast<double>(f.height)));
        out.emplace_back("depth", Value(static_cast<double>(f.depth)));
        out.emplace_back("edge", vec(f.edge));
        out.emplace_back("top_normal", vec(f.top_normal));
        out.emplace_back("clearance", Value(static_cast<double>(f.clearance)));
    }
    if (f.landing_found) out.emplace_back("landing", vec(f.landing));
    out.emplace_back("targets", Value(std::move(targets)));
    out.emplace_back("world", Value(reused ? "reused" : "built"));
    return CommandResult::success(Value(std::move(out)));
}

CommandResult info_cmd(Session& s, const CommandArgs&) {
    const scene::Document& d = *s.active()->doc;
    std::map<std::string, std::int64_t> motions, shapes, joints;
    std::int64_t triggers = 0;
    for (const scene::LocalId id : d.all()) {
        const scene::Entity& e = *d.find(id);
        if (const Value* b = component(e, "RigidBody")) {
            const Value* m = b->find("motion");
            ++motions[m != nullptr && m->type() == Type::String ? m->as_string() : "Dynamic"];
        }
        if (const Value* c = component(e, "Collider")) {
            const Value* sh = c->find("shape");
            ++shapes[sh != nullptr && sh->type() == Type::String ? sh->as_string() : "Box"];
            if (const Value* t = c->find("trigger"); t != nullptr && t->type() == Type::Bool && t->as_bool()) ++triggers;
        }
        if (const Value* jt = component(e, "Joint")) {
            const Value* k = jt->find("kind");
            ++joints[k != nullptr && k->type() == Type::String ? k->as_string() : "Point"];
        }
    }
    Object m, sh, jo;
    for (const auto& [k, v] : motions) m.emplace_back(k, Value(v));
    for (const auto& [k, v] : shapes) sh.emplace_back(k, Value(v));
    for (const auto& [k, v] : joints) jo.emplace_back(k, Value(v));
    return CommandResult::success(Value(Object{{"backend", Value(std::string(ph::backend_version()))},{"bodies", Value(std::move(m))}, {"colliders", Value(std::move(sh))}, {"triggers", Value(triggers)}, {"joints", Value(std::move(jo))}}));
}

schema::Quat qmul(schema::Quat a, schema::Quat b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Value quat(schema::Quat q) { return Value(Array{Value(static_cast<double>(q.x)), Value(static_cast<double>(q.y)), Value(static_cast<double>(q.z)), Value(static_cast<double>(q.w))}); }

constexpr const char* kJointKinds[] = {"Fixed", "Point", "Hinge", "SwingTwist", "Slider", "Distance"};
constexpr const char* kJointNumbers[] = {"spring_frequency", "spring_damping", "motor_target", "motor_speed", "motor_force", "motor_frequency", "motor_damping", "break_force", "break_torque", "friction"};

// A joint whose frame on the second body is where the first body's frame stands now, so the joint holds the scene as it is.
CommandResult joint_add(Session& s, const CommandArgs& a) {
    const scene::LocalId id = id_arg(s, a);
    if (s.active()->doc->find(id) == nullptr) return CommandResult::fail("no entity " + id.str());
    const std::string kind = a.str("kind", "Point");
    if (std::find(std::begin(kJointKinds), std::end(kJointKinds), kind) == std::end(kJointKinds)) return CommandResult::fail("kind: Fixed, Point, Hinge, SwingTwist, Slider or Distance, not '" + kind + "'");
    const std::string motor = a.str("motor", "Off");
    if (motor != "Off" && motor != "Velocity" && motor != "Position") return CommandResult::fail("motor: Off, Velocity or Position, not '" + motor + "'");
    if (motor != "Off" && kind != "Hinge" && kind != "Slider") return CommandResult::fail("motor: a Hinge or a Slider takes one, a " + kind + " does not");
    const std::string other = a.str("body");
    const scene::LocalId body_b = other.empty() ? scene::LocalId{} : scene::LocalId::parse(other);
    if (!other.empty() && (s.active()->doc->find(body_b) == nullptr || body_b == id)) return CommandResult::fail("body: another entity of the scene, not '" + other + "'");
    double v[4] = {0, 0, 0, 1};
    const schema::Vec3 anchor = read_v(a.get("anchor"), v, 3) ? schema::Vec3{static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2])} : schema::Vec3{};
    v[3] = 1;
    const schema::Quat rotation = read_v(a.get("rotation"), v, 4) ? schema::Quat{static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2]), static_cast<float>(v[3])} : schema::Quat{};
    DocumentWorld bake;
    std::string error;
    if (!bake.build(s, error)) return CommandResult::fail(error);
    const auto found_a = bake.inst.entities.find(id), found_b = bake.inst.entities.find(body_b);
    if (found_a == bake.inst.entities.end() || (!other.empty() && found_b == bake.inst.entities.end())) return CommandResult::fail("the scene did not build the entity " + id.str() + " or " + other);
    const ecs::Entity ea = found_a->second;
    ph::sync(bake.world);
    if (!ph::body_state(bake.world, ea).exists) return CommandResult::fail("the entity " + id.str() + " is no physics body: give it a RigidBody or a Collider first");
    if (!other.empty() && !ph::body_state(bake.world, found_b->second).exists) return CommandResult::fail("body: " + other + " is no physics body");
    const schema::Vec3 world = scene::world_matrix(bake.world, ea).transform_point(anchor);
    schema::Vec3 anchor_b = world;
    schema::Quat rotation_b = qmul(ph::joint_space_rotation(bake.world, ea), rotation);
    if (!other.empty()) {
        const ecs::Entity eb = found_b->second;
        anchor_b = scene::world_matrix(bake.world, eb).inverse().transform_point(world);
        const schema::Quat rb = ph::joint_space_rotation(bake.world, eb);
        rotation_b = qmul(schema::Quat{-rb.x, -rb.y, -rb.z, rb.w}, rotation_b);
    }
    double fastened[3] = {0, 0, 0};
    if (read_v(a.get("anchor_b"), fastened, 3)) anchor_b = {static_cast<float>(fastened[0]), static_cast<float>(fastened[1]), static_cast<float>(fastened[2])};
    const schema::Vec3 end = other.empty() ? anchor_b : scene::world_matrix(bake.world, found_b->second).transform_point(anchor_b);
    const double gap = std::hypot(static_cast<double>(end.x - world.x), static_cast<double>(end.y - world.y), static_cast<double>(end.z - world.z));
    const bool distance = kind == "Distance";
    const double travel_min = distance ? std::max(a.num("travel_min", 0), 0.0) : std::min(a.num("travel_min", -1), 0.0);
    const double travel_max = distance ? std::max(a.num("travel_max", gap), travel_min) : std::max(a.num("travel_max", 1), 0.0);
    Object joint{{"kind", Value(kind)}, {"anchor_a", vec(anchor)}, {"rotation_a", quat(rotation)}, {"anchor_b", vec(anchor_b)}, {"rotation_b", quat(rotation_b)},
                 {"limit_min", Value(std::clamp(a.num("limit_min", -180), -180.0, 0.0))}, {"limit_max", Value(std::clamp(a.num("limit_max", 180), 0.0, 180.0))},
                 {"swing_limit", Value(std::clamp(a.num("swing_limit", 180), 0.0, 180.0))}, {"collide_connected", Value(a.flag("collide_connected"))},
                 {"travel_min", Value(travel_min)}, {"travel_max", Value(travel_max)}, {"motor", Value(motor)}};
    for (const char* name : kJointNumbers)
        if (const Value* given = a.get(name); given != nullptr && given->is_number()) joint.emplace_back(name, *given);
    if (!other.empty()) joint.emplace_back("body_b", Value(body_b.str()));
    const scene::Result r = s.apply(scene::cmd_set_component(id, "Joint", Value(joint)));
    if (!r.ok) return CommandResult::fail(r.reason);
    return CommandResult::success(Value(Object{{"id", Value(id.str())}, {"joint", Value(std::move(joint))}}));
}

constexpr CommandParam kBody[] = {{"id", "string", "the entity (default: the primary)", false}, {"motion", "string", "Static, Kinematic or Dynamic (default)", false},
                                  {"mass", "number", "kg; 0 (default): density times volume", false}, {"shape", "string", "the collider's shape when the entity has none (default: fitted)", false}};
constexpr CommandParam kCollider[] = {{"id", "string", "the entity (default: the primary)", false}, {"shape", "string", "Box, Sphere, Capsule, Cylinder, Convex, Mesh, Heightfield or Csg (default: fitted to what it draws)", false},
                                      {"size", "array", "[x, y, z] full extents (default: fitted)", false}, {"center", "array", "[x, y, z] offset in the entity's space (default: fitted, 0 when size is given)", false},
                                      {"trigger", "bool", "reports overlaps and never pushes", false}, {"layer", "number", "0 to 15", false}};
constexpr CommandParam kDrop[] = {{"ids", "array", "local ids to drop (default: the selection)", false}, {"seconds", "number", "simulated seconds at most (default 3)", false}, {"hz", "number", "steps per second (default 60)", false}};
constexpr CommandParam kJoint[] = {{"id", "string", "the entity with the joint, body A (default: the primary)", false}, {"kind", "string", "Fixed, Point (default), Hinge, SwingTwist, Slider or Distance", false},
                                   {"body", "string", "body B's local id (default: the world)", false}, {"anchor", "array", "[x, y, z] the joint's point in A's entity space", false},
                                   {"rotation", "array", "[x, y, z, w] the frame in A's entity space: +x the hinge, twist or slide axis", false}, {"limit_min", "number", "degrees, -180 to 0 (default -180)", false},
                                   {"limit_max", "number", "degrees, 0 to 180 (default 180)", false}, {"swing_limit", "number", "SwingTwist's cone half angle in degrees (default 180)", false},
                                   {"collide_connected", "bool", "the two bodies collide with each other", false},
                                   {"anchor_b", "array", "[x, y, z] the point on body B in its entity space, the world's without one (default: where A's point stands)", false},
                                   {"travel_min", "number", "metres: a Slider's way back, up to 0 (default -1); a Distance's shortest length (default 0)", false},
                                   {"travel_max", "number", "metres: a Slider's way along +x (default 1); a Distance's longest length (default: as far apart as the points are)", false},
                                   {"spring_frequency", "number", "Hz: the limits of a Hinge, Slider or Distance give as a spring (default 0: hard)", false},
                                   {"spring_damping", "number", "of critical damping (default 1)", false},
                                   {"motor", "string", "Off (default), Velocity or Position; for a Hinge or a Slider", false},
                                   {"motor_target", "number", "Position: degrees or metres", false}, {"motor_speed", "number", "Velocity: degrees or metres a second", false},
                                   {"motor_force", "number", "the most the motor pushes with, N m or N (default 0: no bound)", false},
                                   {"motor_frequency", "number", "Hz of the Position motor's spring (default 2)", false}, {"motor_damping", "number", "of critical damping (default 1)", false},
                                   {"break_force", "number", "N that break the joint (default 0: never)", false}, {"break_torque", "number", "N m that break the joint (default 0: never)", false},
                                   {"friction", "number", "N m against turning, Hinge and SwingTwist (default 0)", false}};
constexpr CommandParam kTraversal[] = {{"origin", "array", "[x, y, z] the feet", true}, {"direction", "array", "[x, y, z] the look", true}, {"id", "string", "an entity whose Traversal gives the settings", false},
                                       {"radius", "number", "the capsule's radius (default 0.28)", false}, {"height", "number", "the capsule's height (default 1.8)", false}};
constexpr CommandParam kRay[] = {{"origin", "array", "[x, y, z]", true}, {"direction", "array", "[x, y, z]", true}, {"distance", "number", "metres (default 1000)", false}, {"triggers", "bool", "hit triggers too", false}, {"plane_2d", "bool", "hit the XY bodies at z 0 in place of the 3D ones", false}};
}  // namespace

void link_physics_material_commands() noexcept;  // physics_material_commands.cpp: physics.material.*
void link_physics_editor_commands() noexcept { ph::link_physics_components(); link_physics_material_commands(); }

bool DocumentWorld::build(Session& s, std::string& error) {
    OpenDocument* d = s.active();
    if (d == nullptr) { error = "no active scene"; return false; }
    if (s.project() == nullptr) { error = "no project"; return false; }
    std::vector<scene::Issue> issues;
    const PrefabsNow prefabs(s);
    (void)scene::expand_prefabs(*d->doc, prefabs.load, doc, issues, prefabs.cache);
    // the document's mesh colliders, as a played world gets them, from the editor's own asset database (imports not yet saved)
    std::set<std::uint64_t> bound;
    std::vector<std::string> mesh_issues;
    if (s.assets() != nullptr) (void)ph::bind_document_meshes(*s.assets(), doc, bound, mesh_issues);
    for (const std::string& i : mesh_issues) s.log(core::Severity::Warning, "physics", i);
    ph::link_physics_components();
    inst = scene::instantiate(doc, world);
    for (const auto& [id, e] : inst.entities) local_of[e.id()] = id;
    csg::update(world, true);
    csg::update_combines(world, true);
    return true;
}

DocumentWorld::~DocumentWorld() { ph::release(world); csg::release(world); }

std::string DocumentWorld::local(ecs::Entity e) const {
    const auto it = local_of.find(e.id());
    return it != local_of.end() ? it->second.str() : std::string();
}

void append_shape_fields(Session& s, const scene::Document& doc, scene::LocalId id, std::string_view type, FieldValues& fields) {
    const scene::Entity* e = doc.find(id);
    if (e == nullptr || type != "Collider" || fields.empty() || fields.front().first != "shape" || fields.front().second.type() != Type::String) return;
    const std::map<std::string, Value> shown = e->prefab != nullptr ? prefab_effective_root_components(s, *e) : e->components;
    const auto held = shown.find("Collider");
    if (held == shown.end()) return;
    const auto metres = [](std::string_view k) { return k == "Box" || k == "Sphere" || k == "Capsule" || k == "Cylinder"; };
    const auto scales = [](std::string_view k) { return k == "Convex" || k == "Mesh"; };
    const Value* was = held->second.find("shape");
    const std::string from = was != nullptr && was->type() == Type::String ? was->as_string() : "Box", to = fields.front().second.as_string();
    if (!(metres(to) && !metres(from)) && !(scales(to) && !scales(from))) return;
    const Value fit = metres(to) ? fitted_collider(s, doc, *e, to) : Value(Object{});
    for (const auto& [name, absent] : {std::pair{"size", 1.0}, std::pair{"center", 0.0}}) {
        double now[3] = {absent, absent, absent}, wanted[3] = {absent, absent, absent};
        (void)read_v(held->second.find(name), now, 3);
        (void)read_v(fit.find(name), wanted, 3);
        if (!std::equal(now, now + 3, wanted)) fields.emplace_back(name, vec(wanted[0], wanted[1], wanted[2]));
    }
}

Value collider_that_fits(Session& s, const scene::Document& doc, scene::LocalId id) {
    const scene::Entity* e = doc.find(id);
    return e != nullptr ? fitted_collider(s, doc, *e, {}) : Value(Object{});
}

const TraversalOverlay* traversal_overlay(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("traversal.query");
    if (slot == nullptr) return nullptr;
    const TraversalDraw& draw = static_cast<const TraversalDraw&>(*slot);
    return draw.doc == s.active() ? &draw.overlay : nullptr;
}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("physics.body.add", "Add Rigid Body", "Entity", "", "makes the entity a physics body (RigidBody) with a collider fitted to what it draws when it has none (manual 35)", kBody, &body_add, true, true, true, None);
JAGE_EDITOR_COMMAND("physics.collider.add", "Add Collider", "Entity", "", "adds or replaces the entity's Collider, fitted to what it and its children draw unless shape and size are given", kCollider, &collider_add, true, true, true, None);
JAGE_EDITOR_COMMAND("physics.joint.add", "Add Joint", "Entity", "", "joins the entity's body to another body or the world (Fixed, Point, Hinge, SwingTwist, Slider, Distance), with limits, a spring, a motor and a breaking load; the other frame is set where the joint stands now (manual 35)", kJoint, &joint_add, true, true, true, None);
JAGE_EDITOR_COMMAND("physics.drop", "Drop to Rest", "Entity", "", "settles the selected entities under gravity in a bake world (the rest of the scene holds still) and writes their poses back as one edit", kDrop, &drop, true, true, true, None);
JAGE_EDITOR_COMMAND("physics.raycast", "Physics Raycast", "Entity", "", "the first collider a ray hits in the scene as physics sees it: its id, the body's, distance, point and normal; the physics world is kept until the session changes (world: built or reused)", kRay, &raycast_cmd, true, true, false, None);
JAGE_EDITOR_COMMAND("traversal.query", "Traversal Query", "Entity", "", "what a character standing at origin and looking along direction could do (manual 32): step, vault, mantle or the refusal with every measurement and the warp targets; id takes the settings of an entity's Traversal; drawn by the Traversal Query helper", kTraversal, &traversal_query, true, true, false, None);
JAGE_EDITOR_COMMAND("physics.info", "Physics Info", "Entity", "", "the scene's bodies by motion, colliders by shape, triggers, joints by kind and the physics backend with its version", {}, &info_cmd, true, true, false, None);
