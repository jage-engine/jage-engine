// Greybox brushes in the editor: the csg.* commands (each one scene edit, so undo goes through the document) and the live preview.
#include <algorithm>
#include <initializer_list>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <tuple>

#include "in_document.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/csg/body.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/csg.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/transform.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
namespace csg = jage::csg;

constexpr std::string_view kCombine = "CsgCombine";
constexpr std::string_view kBrush = "CsgBrush";

std::string hex(std::uint64_t h) { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h)); return b; }
Value vec(const csg::Vec3d& v) { return Value(Array{Value(v.x), Value(v.y), Value(v.z)}); }
bool read_v(const Value* v, double* out, std::size_t n) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() < n) return false;
    for (std::size_t i = 0; i < n; ++i) { if (!v->as_array()[i].is_number()) return false; out[i] = v->as_array()[i].as_double(); }
    return true;
}
bool one_of(std::string_view v, std::initializer_list<std::string_view> names) { return std::find(names.begin(), names.end(), v) != names.end(); }
bool has(const scene::Document& d, scene::LocalId id, std::string_view type) { const scene::Entity* e = d.find(id); return e != nullptr && e->components.contains(std::string(type)); }
scene::LocalId id_arg(Session& s, const CommandArgs& a, std::string_view key = "id") {
    const std::string v = a.str(key);
    return v.empty() || v == "primary" ? s.primary() : scene::LocalId::parse(v);
}
CommandResult fail_scene(const scene::Result& r) { return CommandResult::fail(r.reason); }

// the root combines of a document: a CsgCombine without a CSG ancestor
std::vector<scene::LocalId> root_combines(const scene::Document& d, bool preview_only = false) {
    std::vector<scene::LocalId> out;
    for (const scene::LocalId id : d.all()) {
        if (!has(d, id, kCombine)) continue;
        const scene::Entity* e = d.find(id);
        const auto en = e->components.find("Enabled");
        const Value* on = en != e->components.end() ? en->second.find("value") : nullptr;
        if (preview_only && on != nullptr && on->type() == Type::Bool && !on->as_bool()) continue;  // a baked, hidden combine leaves the view
        if (e->parent.valid() && (csg::combine_of(d, e->parent).valid() || has(d, e->parent, kBrush))) continue;
        out.push_back(id);
    }
    return out;
}
scene::LocalId root_combine_of(const scene::Document& d, scene::LocalId id) {
    scene::LocalId found;
    for (const scene::Entity* e = d.find(id); e != nullptr; e = e->parent.valid() ? d.find(e->parent) : nullptr) if (e->components.contains(std::string(kCombine))) found = e->id;
    return found;
}

// The result summary every command reports: volume, area, bounds, counts, submeshes with their slots, the mesh hash.
Value summary(const csg::Solid& solid, const csg::Mesh& m) {
    const csg::Bounds b = solid.bounds();
    Object o;
    o.emplace_back("volume", Value(solid.volume()));
    o.emplace_back("area", Value(solid.surface_area()));
    o.emplace_back("min", vec(b.min));
    o.emplace_back("max", vec(b.max));
    o.emplace_back("triangles", Value(static_cast<std::int64_t>(m.triangle_count())));
    o.emplace_back("vertices", Value(static_cast<std::int64_t>(m.positions.size())));
    Array subs;
    for (std::size_t i = 0; i < m.submeshes.size(); ++i) subs.emplace_back(Value(Object{{"material", Value(static_cast<std::int64_t>(m.materials[i]))}, {"triangles", Value(static_cast<std::int64_t>(m.submeshes[i].size() / 3))}}));
    o.emplace_back("submeshes", Value(std::move(subs)));
    o.emplace_back("hash", Value(hex(m.hash())));
    return Value(std::move(o));
}

// A combine (or, with `brush`, a brush alone in its frame) evaluated synchronously: what csg.info, collider, bake and export use.
bool evaluate(Session& s, const scene::Document& d, scene::LocalId id, csg::Solid& solid, csg::Mesh& mesh, csg::CsgTree& tree, std::string& error) {
    if (has(d, id, kBrush) && !has(d, id, kCombine)) {
        csg::CsgBrush b;
        (void)csg::read_brush(d, id, b);
        const scene::LocalId c = csg::combine_of(d, id);
        if (c.valid()) (void)csg::read_combine(d, c, tree.settings);
        if (!csg::brush_solid(b, tree.settings.uv, csg::to_mat4d(prefab_world_matrix(s, d, id)), solid, error, {tree.settings.uv_layout, false})) return false;
        return solid.to_mesh(mesh, error);
    }
    if (!csg::tree_from_document(d, id, tree, error)) return false;
    solid = csg::evaluate(tree);
    if (!solid.valid(error)) return false;
    return csg::combine_mesh(tree, solid, mesh, error);
}

// ---- the preview ----------------------------------------------------------------------------------------------------
struct PreviewEntry {
    CsgPreviewCombine shown;
    csg::Task task;
    std::shared_ptr<csg::Mesh> job_mesh;
    std::uint64_t pending = 0;
    csg::Mat4d pending_world;
};
struct OutlineEntry { std::uint64_t key = 0; CsgPreviewBrush shown; };
struct PreviewState final : CommandState {
    const scene::Document* doc = nullptr;
    std::map<scene::LocalId, PreviewEntry> combines;
    std::map<scene::LocalId, OutlineEntry> outlines;
    CsgPreview view;
    // the active scene's content the last walk saw (OpenDocument::revision), and whether it looked for combines
    bool walked = false, walked_meshes = false;
    std::uint64_t walked_revision = 0, walked_project = 0;
};
// the session owns it: a session built at a destroyed one's address starts without a preview
PreviewState& state(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("csg.preview");
    if (!slot) slot = std::make_unique<PreviewState>();
    return static_cast<PreviewState&>(*slot);
}
const scene::Document* shown_document(Session& s) {
    if (s.playing()) return s.play_document();
    return s.active() != nullptr ? s.active()->doc.get() : nullptr;
}

// Feature edges of a brush in world space: edges whose two faces meet at more than 20 degrees.
std::vector<std::array<csg::Vec3d, 2>> feature_edges(const csg::CsgBrush& b, const csg::Mat4d& world) {
    std::vector<std::array<csg::Vec3d, 2>> out;
    csg::Mesh m;
    std::string error;
    if (!csg::brush_mesh(b, csg::CsgFace{}, world, m, error)) return out;
    using Key = std::array<float, 6>;
    std::map<Key, std::vector<csg::Vec3d>> faces;
    for (const std::vector<std::uint32_t>& sm : m.submeshes)
        for (std::size_t t = 0; t + 2 < sm.size(); t += 3) {
            const csg::Vec3 p[3] = {m.positions[sm[t]], m.positions[sm[t + 1]], m.positions[sm[t + 2]]};
            const csg::Vec3d e1{static_cast<double>(p[1].x - p[0].x), static_cast<double>(p[1].y - p[0].y), static_cast<double>(p[1].z - p[0].z)};
            const csg::Vec3d e2{static_cast<double>(p[2].x - p[0].x), static_cast<double>(p[2].y - p[0].y), static_cast<double>(p[2].z - p[0].z)};
            csg::Vec3d n{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
            const double len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
            if (len < 1e-12) continue;
            n = {n.x / len, n.y / len, n.z / len};
            for (int k = 0; k < 3; ++k) {
                csg::Vec3 a = p[k], c = p[(k + 1) % 3];
                if (std::tie(c.x, c.y, c.z) < std::tie(a.x, a.y, a.z)) std::swap(a, c);
                faces[Key{a.x, a.y, a.z, c.x, c.y, c.z}].push_back(n);
            }
        }
    for (const auto& [k, ns] : faces) {
        const bool sharp = ns.size() != 2 || ns[0].x * ns[1].x + ns[0].y * ns[1].y + ns[0].z * ns[1].z < 0.94;
        if (!sharp) continue;
        out.push_back({world.point({static_cast<double>(k[0]), static_cast<double>(k[1]), static_cast<double>(k[2])}), world.point({static_cast<double>(k[3]), static_cast<double>(k[4]), static_cast<double>(k[5])})});
    }
    return out;
}

std::uint64_t outline_key(const csg::CsgBrush& b, const csg::Mat4d& world) {
    std::string text = core::json::write(csg::to_json(b));
    for (const double v : world.m) { char buf[32]; std::snprintf(buf, sizeof buf, "%.9g,", v); text += buf; }
    return core::fnv1a64(text);
}

}  // namespace

CsgPreview& csg_preview(Session& s JAGE_LIFETIMEBOUND) { return state(s).view; }

bool csg_preview_update(Session& s, bool wait, bool meshes) {
    JAGE_PROFILE_ZONE("csg.combine.preview", "csg");
    PreviewState& st = state(s);
    const scene::Document* d = shown_document(s);
    bool changed = false;
    if (d != st.doc) { for (auto& [id, e] : st.combines) if (e.task.valid()) (void)e.task.take(); st.combines.clear(); st.outlines.clear(); st.doc = d; changed = true; }
    if (d == nullptr) { if (!st.view.combines.empty() || !st.view.brushes.empty()) { st.view.combines.clear(); st.view.brushes.clear(); changed = true; } return changed; }
    // the active scene as the last walk saw it, with no combine in work: nothing new to find, and no walk over its entities
    const OpenDocument* open = s.playing() ? nullptr : s.active();
    if (changed) st.walked = false;
    if (open != nullptr && st.walked && st.walked_meshes == meshes && st.walked_revision == open->revision && st.walked_project == s.project_revision() &&
        std::ranges::none_of(st.combines, [](const auto& entry) { return entry.second.task.valid(); })) return false;
    const std::vector<scene::LocalId> roots = meshes ? root_combines(*d, true) : std::vector<scene::LocalId>{};
    for (const scene::LocalId id : roots) {
        PreviewEntry& e = st.combines[id];
        e.shown.combine = id;
        csg::CsgTree tree;
        std::string error;
        if (!csg::tree_from_document(*d, id, tree, error)) { if (!e.shown.mesh.submeshes.empty()) { e.shown.mesh = csg::Mesh{}; e.shown.tree_hash = 0; changed = true; } continue; }
        const std::uint64_t h = tree.hash();
        if (!e.task.valid() && h != e.shown.tree_hash && h != e.pending) {
            e.pending = h;
            e.pending_world = tree.root.world;
            e.job_mesh = std::make_shared<csg::Mesh>();
            e.task = csg::submit([tree, out = e.job_mesh] {
                csg::Solid r = csg::evaluate(tree);
                std::string err;
                if (!csg::combine_mesh(tree, r, *out, err)) *out = csg::Mesh{};
                return r;
            }, "csg.combine.preview");
        }
        if (e.task.valid() && wait) e.task.wait();
        if (e.task.valid() && e.task.done()) {
            (void)e.task.take();
            e.shown.mesh = std::move(*e.job_mesh);
            e.job_mesh.reset();
            e.shown.world = e.pending_world;
            e.shown.tree_hash = e.pending;
            e.pending = 0;
            changed = true;
            // a tree that changed while the job ran starts its own job next pass
            if (wait && h != e.shown.tree_hash) return csg_preview_update(s, wait) || changed;
        }
        e.shown.building = e.task.valid();
    }
    for (auto it = st.combines.begin(); it != st.combines.end();) {
        if (std::find(roots.begin(), roots.end(), it->first) != roots.end()) { ++it; continue; }
        if (it->second.task.valid()) (void)it->second.task.take();
        it = st.combines.erase(it);
        changed = true;
    }
    // brush outlines
    std::vector<scene::LocalId> brushes;
    for (const scene::LocalId id : d->all()) if (has(*d, id, kBrush)) brushes.push_back(id);
    for (const scene::LocalId id : brushes) {
        csg::CsgBrush b;
        (void)csg::read_brush(*d, id, b);
        const csg::Mat4d world = csg::to_mat4d(prefab_world_matrix(s, *d, id));
        OutlineEntry& o = st.outlines[id];
        const std::uint64_t key = outline_key(b, world);
        if (o.key == key) continue;
        o.key = key;
        o.shown.brush = id;
        o.shown.operation = b.operation;
        o.shown.edges = feature_edges(b, world);
        changed = true;
    }
    for (auto it = st.outlines.begin(); it != st.outlines.end();) { if (std::find(brushes.begin(), brushes.end(), it->first) == brushes.end()) { it = st.outlines.erase(it); changed = true; } else ++it; }
    if (changed) {
        st.view.combines.clear();
        for (const auto& [id, e] : st.combines) st.view.combines.push_back(e.shown);
        st.view.brushes.clear();
        for (const auto& [id, o] : st.outlines) st.view.brushes.push_back(o.shown);
    } else {
        for (CsgPreviewCombine& c : st.view.combines) { const auto it = st.combines.find(c.combine); if (it != st.combines.end()) c.building = it->second.shown.building; }
    }
    st.walked = open != nullptr;
    st.walked_meshes = meshes;
    st.walked_revision = open != nullptr ? open->revision : 0;
    st.walked_project = s.project_revision();
    return changed;
}

void bind_greybox_materials(Session& s, renderer::Renderer& r, ecs::World& world, const renderer::RenderSettings* settings, bool scenes, GreyboxBinding& binding) {
    if (s.assets() == nullptr || s.project() == nullptr || r.awaiting_documents()) return;  // the render children's rows ask the streamer
    if (binding.assets != s.assets_revision()) binding = GreyboxBinding{s.assets_revision(), {}};
    Array wanted;
    for (const auto& [entity, mesh] : csg::render_meshes(world))
        for (const std::uint64_t id : mesh.materials)
            if (id != 0 && r.bound_material(id) == 0xFFFFFFFFu && binding.tried.insert(id).second) wanted.emplace_back(assets::AssetId{id}.str());
    if (wanted.empty()) return;
    scene::Document doc;
    doc.create("greybox", {}).components["MeshRenderer"] = Value(Object{{"materials", Value(std::move(wanted))}});
    std::string error;
    {
        const auto lock = s.asset_lock();
        (void)renderer::bind_project_assets(r, *s.project(), *s.assets(), doc, error, settings, scenes ? renderer::Renderer::AssetOwner::Scenes : renderer::Renderer::AssetOwner::Caller);
    }
    if (!error.empty()) s.log(core::Severity::Warning, "viewport", error);
}

std::vector<csg::Vec3d> csg_snap_targets(Session& s, scene::LocalId combine, scene::LocalId except) {
    std::vector<csg::Vec3d> out;
    const scene::Document* d = shown_document(s);
    if (d == nullptr || !combine.valid()) return out;
    for (const scene::LocalId id : d->subtree(combine)) {
        if (id == except || !has(*d, id, kBrush)) continue;
        csg::CsgBrush b;
        (void)csg::read_brush(*d, id, b);
        const std::vector<csg::Vec3d> v = csg::brush_world_vertices(b, csg::to_mat4d(prefab_world_matrix(s, *d, id)));
        out.insert(out.end(), v.begin(), v.end());
    }
    return out;
}

namespace {

// an entity with Transform and one CSG component in one undoable batch; replays pass the ids the first run assigned
CommandResult create_with(Session& s, const CommandArgs& a, std::string_view name, scene::LocalId parent, std::string_view type, Value component) {
    scene::Document& d = *s.active()->doc;
    const scene::LocalId id = a.str("id").empty() ? d.next_id() : scene::LocalId::parse(a.str("id"));
    const std::string stable_text = a.str("stable");
    const std::uint64_t stable = stable_text.empty() ? scene::random_stable_id() : std::strtoull(stable_text.c_str(), nullptr, 16);
    double pos[3] = {0, 0, 0}, rot[4] = {0, 0, 0, 1};
    (void)read_v(a.get("position"), pos, 3);
    (void)read_v(a.get("rotation"), rot, 4);
    scene::Command c = scene::cmd_create(name, parent, a.get("index") != nullptr ? static_cast<std::uint32_t>(a.num("index")) : 0xFFFFFFFFu, id);
    c.stable = stable;
    Object t;
    t.emplace_back("position", Value(Array{Value(pos[0]), Value(pos[1]), Value(pos[2])}));
    t.emplace_back("rotation", Value(Array{Value(rot[0]), Value(rot[1]), Value(rot[2]), Value(rot[3])}));
    t.emplace_back("scale", Value(Array{Value(1.0), Value(1.0), Value(1.0)}));
    const scene::Result r = s.apply(scene::cmd_batch({c, scene::cmd_set_component(id, "Transform", Value(std::move(t))), scene::cmd_set_component(id, type, std::move(component))}));
    if (!r.ok) return fail_scene(r);
    const scene::LocalId at = s.select_created(id);
    Object o;
    o.emplace_back("created", Value(at.str()));
    if (const scene::Entity* e = s.active()->doc->find(at)) { const auto it = e->components.find(std::string(type)); if (it != e->components.end()) o.emplace_back(std::string(type), it->second); }
    CommandResult res = CommandResult::success(Value(std::move(o)));
    Object resolved = a.params.type() == Type::Object ? a.params.as_object() : Object{};
    resolved.erase(std::remove_if(resolved.begin(), resolved.end(), [](const auto& kv) { return kv.first == "id" || kv.first == "stable"; }), resolved.end());
    resolved.emplace_back("id", Value(id.str()));
    resolved.emplace_back("stable", Value(hex(stable)));
    res.resolved = Value(std::move(resolved));
    return res;
}

CommandResult combine_create(Session& s, const CommandArgs& a) {
    const scene::LocalId parent = a.str("parent").empty() ? scene::LocalId{} : id_arg(s, a, "parent");
    Object c;
    if (const Value* m = a.get("materials")) c.emplace_back("materials", *m);
    if (const Value* v = a.get("smoothing_angle")) c.emplace_back("smoothing_angle", *v);
    return create_with(s, a, a.str("name", "Greybox"), parent, kCombine, Value(std::move(c)));
}

CommandResult brush_create(Session& s, const CommandArgs& a) {
    const scene::Document& d = *s.active()->doc;
    scene::LocalId parent = a.str("parent").empty() ? csg::combine_of(d, s.primary()) : id_arg(s, a, "parent");
    if (!parent.valid() || d.find(parent) == nullptr) return CommandResult::fail("no combine to add the brush to: select one, pass parent, or create one with csg.combine.create");
    if (!has(d, parent, kCombine) && !has(d, parent, kBrush)) return CommandResult::fail("the parent " + parent.str() + " is neither a CsgCombine nor a CsgBrush");
    Object b;
    const std::string shape = a.str("shape", "Box");
    if (!one_of(shape, {"Box", "Cylinder", "Sphere", "Cone", "Wedge", "Stairs", "Polygon"})) return CommandResult::fail("shape: Box, Cylinder, Sphere, Cone, Wedge, Stairs or Polygon, not " + shape);
    if (!one_of(a.str("operation", "Add"), {"Add", "Subtract", "Intersect"})) return CommandResult::fail("operation: Add, Subtract or Intersect, not " + a.str("operation"));
    b.emplace_back("shape", Value(shape));
    b.emplace_back("operation", Value(a.str("operation", "Add")));
    for (const char* key : {"size", "points", "faces"}) if (const Value* v = a.get(key)) b.emplace_back(key, *v);
    // counts arrive as doubles from the CLI's key=value pairs
    for (const char* key : {"segments", "steps"}) if (const Value* v = a.get(key); v != nullptr && v->is_number()) b.emplace_back(key, Value(static_cast<std::int64_t>(jage::core::saturate_cast<long long>(std::round(v->as_double())))));
    return create_with(s, a, a.str("name", shape), parent, kBrush, Value(std::move(b)));
}

CommandResult brush_operation(Session& s, const CommandArgs& a) {
    if (!one_of(a.str("operation"), {"Add", "Subtract", "Intersect"})) return CommandResult::fail("operation: Add, Subtract or Intersect, not '" + a.str("operation") + "'");
    const scene::LocalId id = id_arg(s, a);
    if (!has(*s.active()->doc, id, kBrush) && !has(*s.active()->doc, id, kCombine)) return CommandResult::fail("entity " + id.str() + " is no brush or combine");
    const std::string type = has(*s.active()->doc, id, kBrush) ? std::string(kBrush) : std::string(kCombine);
    const scene::Result r = s.apply(scene::cmd_set_property(id, type, "operation", Value(a.str("operation"))));
    if (!r.ok) return fail_scene(r);
    return CommandResult::success(Value(Object{{"id", Value(id.str())}, {"operation", Value(a.str("operation"))}}));
}

CommandResult brush_order(Session& s, const CommandArgs& a) {
    const scene::Document& d = *s.active()->doc;
    const scene::LocalId id = id_arg(s, a);
    const scene::Entity* e = d.find(id);
    if (e == nullptr || !e->parent.valid()) return CommandResult::fail("entity " + id.str() + " has no combine to be ordered in");
    const std::vector<scene::LocalId>& siblings = d.find(e->parent)->children;
    const auto at = static_cast<std::int64_t>(std::find(siblings.begin(), siblings.end(), id) - siblings.begin());
    std::int64_t to = a.get("index") != nullptr ? static_cast<std::int64_t>(a.num("index")) : at + static_cast<std::int64_t>(a.num("delta", 0));
    to = std::clamp<std::int64_t>(to, 0, static_cast<std::int64_t>(siblings.size()) - 1);
    if (to != at) { const scene::Result r = s.apply(scene::cmd_reparent(id, e->parent, static_cast<std::uint32_t>(to))); if (!r.ok) return fail_scene(r); }
    Array order;
    for (const scene::LocalId c : d.find(d.find(id)->parent)->children) order.emplace_back(c.str());
    return CommandResult::success(Value(Object{{"id", Value(id.str())}, {"index", Value(to)}, {"order", Value(std::move(order))}}));
}

CommandResult snap_cmd(Session& s, const CommandArgs& a) {
    const scene::Document& d = *s.active()->doc;
    const scene::LocalId id = id_arg(s, a);
    const scene::Entity* e = d.find(id);
    if (e == nullptr || !has(d, id, kBrush)) return CommandResult::fail("entity " + id.str() + " is no brush");
    double pos[3] = {0, 0, 0};
    const auto tr = e->components.find("Transform");
    if (tr != e->components.end()) (void)read_v(tr->second.find("position"), pos, 3);
    csg::CsgBrush b;
    (void)csg::read_brush(d, id, b);
    std::vector<scene::Command> edits;
    double target[3];
    std::string mode;
    if (read_v(a.get("target"), target, 3)) {
        mode = "vertex";
        csg::Vec3d off;
        if (!csg::vertex_snap_offset(csg::brush_world_vertices(b, csg::to_mat4d(prefab_world_matrix(s, d, id))), {target[0], target[1], target[2]}, off)) return CommandResult::fail("the brush has no vertices");
        // the world offset in the parent's frame
        const csg::Mat4d parent = e->parent.valid() ? csg::to_mat4d(prefab_world_matrix(s, d, e->parent)) : csg::Mat4d::identity();
        const csg::Vec3d local = parent.inverse().direction(off);
        pos[0] += local.x; pos[1] += local.y; pos[2] += local.z;
    } else {
        mode = "grid";
        const double step = a.num("grid", csg_preview(s).grid);
        if (!(step > 0)) return CommandResult::fail("grid: a positive step in metres");
        csg_preview(s).grid = step;
        for (double& p : pos) p = csg::snap(p, step);
        if (a.flag("size")) {
            const double size[3] = {csg::snap(static_cast<double>(b.size.x), step), csg::snap(static_cast<double>(b.size.y), step), csg::snap(static_cast<double>(b.size.z), step)};
            edits.push_back(scene::cmd_set_property(id, kBrush, "size", Value(Array{Value(std::max(step, size[0])), Value(std::max(step, size[1])), Value(std::max(step, size[2]))})));
        }
    }
    edits.push_back(scene::cmd_set_property(id, "Transform", "position", Value(Array{Value(pos[0]), Value(pos[1]), Value(pos[2])})));
    const scene::Result r = s.apply(edits.size() == 1 ? edits[0] : scene::cmd_batch(std::move(edits)));
    if (!r.ok) return fail_scene(r);
    Object o;
    o.emplace_back("id", Value(id.str()));
    o.emplace_back("mode", Value(mode));
    o.emplace_back("position", vec({pos[0], pos[1], pos[2]}));
    if (const scene::Entity* now = d.find(id)) { const auto it = now->components.find(std::string(kBrush)); if (it != now->components.end()) if (const Value* sz = it->second.find("size")) o.emplace_back("size", *sz); }
    return CommandResult::success(Value(std::move(o)));
}

CommandResult rebuild_cmd(Session& s, const CommandArgs& a) {
    const scene::Document& d = *s.active()->doc;
    std::vector<scene::LocalId> ids = root_combines(d);
    if (!a.str("id").empty()) ids = {root_combine_of(d, id_arg(s, a))};
    (void)csg_preview_update(s, true);
    Array out;
    for (const scene::LocalId id : ids) {
        csg::Solid solid;
        csg::Mesh mesh;
        csg::CsgTree tree;
        std::string error;
        if (!id.valid() || !evaluate(s, d, id, solid, mesh, tree, error)) return CommandResult::fail(error.empty() ? std::string("no combine") : error);
        Value v = summary(solid, mesh);
        v.set("id", Value(id.str()));
        out.emplace_back(std::move(v));
    }
    return CommandResult::success(Value(Object{{"combines", Value(std::move(out))}}));
}

CommandResult info_cmd(Session& s, const CommandArgs& a) {
    const scene::Document& d = *s.active()->doc;
    scene::LocalId id = id_arg(s, a);
    if (a.str("id").empty()) id = root_combine_of(d, id);
    if (!id.valid() || d.find(id) == nullptr) return CommandResult::fail("no combine or brush selected");
    csg::Solid solid;
    csg::Mesh mesh;
    csg::CsgTree tree;
    std::string error;
    if (!evaluate(s, d, id, solid, mesh, tree, error)) return CommandResult::fail(error);
    Value v = summary(solid, mesh);
    v.set("id", Value(id.str()));
    v.set("kind", Value(has(d, id, kCombine) ? "combine" : "brush"));
    return CommandResult::success(std::move(v));
}

Value collider_json(const csg::ColliderShapes& c, csg::CsgCollider mode) {
    Object o;
    o.emplace_back("mode", Value(mode == csg::CsgCollider::Convex ? "Convex" : "Exact"));
    if (mode == csg::CsgCollider::Convex) {
        Array hulls;
        for (const std::vector<csg::Vec3>& h : c.hulls) hulls.emplace_back(static_cast<std::int64_t>(h.size()));
        o.emplace_back("hulls", Value(std::move(hulls)));
    } else {
        o.emplace_back("triangles", Value(static_cast<std::int64_t>(c.indices.size() / 3)));
        o.emplace_back("vertices", Value(static_cast<std::int64_t>(c.vertices.size())));
    }
    return Value(std::move(o));
}
bool mode_arg(const CommandArgs& a, csg::CsgCollider fallback, csg::CsgCollider& out) {
    const std::string m = a.str("mode");
    if (m.empty()) { out = fallback == csg::CsgCollider::None ? csg::CsgCollider::Exact : fallback; return true; }
    if (m == "Exact") { out = csg::CsgCollider::Exact; return true; }
    if (m == "Convex") { out = csg::CsgCollider::Convex; return true; }
    return false;
}

CommandResult collider_cmd(Session& s, const CommandArgs& a) {
    const scene::Document& d = *s.active()->doc;
    const scene::LocalId id = a.str("id").empty() ? root_combine_of(d, s.primary()) : id_arg(s, a);
    if (!has(d, id, kCombine)) return CommandResult::fail("no combine: pass id or select one");
    csg::Solid solid;
    csg::Mesh mesh;
    csg::CsgTree tree;
    std::string error;
    if (!evaluate(s, d, id, solid, mesh, tree, error)) return CommandResult::fail(error);
    csg::CsgCollider mode;
    if (!mode_arg(a, tree.settings.collider, mode)) return CommandResult::fail("mode: Exact or Convex");
    if (mode != tree.settings.collider) { const scene::Result r = s.apply(scene::cmd_set_property(id, kCombine, "collider", Value(mode == csg::CsgCollider::Convex ? "Convex" : "Exact"))); if (!r.ok) return fail_scene(r); }
    Value v = collider_json(csg::collider_from(solid, mesh, mode), mode);
    v.set("id", Value(id.str()));
    return CommandResult::success(std::move(v));
}

// The baked model: one mesh and node per material slot (<name>_<slot>), the collider as UCX_<name>_<i> meshes.
assets::Model bake_model(const csg::Mesh& mesh, const csg::ColliderShapes& collider, csg::CsgCollider mode, const std::string& name, std::vector<std::string>& mesh_names) {
    assets::Model joined = csg::to_model(mesh, name);
    assets::Model out;
    out.materials = joined.materials;
    for (std::size_t i = 0; i < joined.meshes[0].primitives.size(); ++i) {
        assets::MeshData md;
        md.name = name + "_" + std::to_string(mesh.materials[i]);
        md.primitives.push_back(joined.meshes[0].primitives[i]);
        md.primitives.back().name = md.name;
        mesh_names.push_back(md.name);
        assets::NodeData node;
        node.name = md.name;
        node.mesh = static_cast<int>(out.meshes.size());
        out.roots.push_back(static_cast<int>(out.nodes.size()));
        out.nodes.push_back(node);
        out.meshes.push_back(std::move(md));
    }
    auto add_collider = [&](std::vector<csg::Vec3> positions, std::vector<std::uint32_t> indices) {
        assets::MeshPrimitive p;
        p.name = "UCX_" + name + "_" + std::to_string(out.meshes.size() - mesh_names.size());
        p.positions = std::move(positions);
        p.indices = std::move(indices);
        p.normals.assign(p.positions.size(), {0, 1, 0});
        if (!p.positions.empty()) { p.bounds_min = p.bounds_max = p.positions[0]; for (const csg::Vec3& q : p.positions) { p.bounds_min = {std::min(p.bounds_min.x, q.x), std::min(p.bounds_min.y, q.y), std::min(p.bounds_min.z, q.z)}; p.bounds_max = {std::max(p.bounds_max.x, q.x), std::max(p.bounds_max.y, q.y), std::max(p.bounds_max.z, q.z)}; } }
        assets::MeshData md;
        md.name = p.name;
        md.primitives.push_back(std::move(p));
        assets::NodeData node;
        node.name = md.name;
        node.mesh = static_cast<int>(out.meshes.size());
        out.roots.push_back(static_cast<int>(out.nodes.size()));
        out.nodes.push_back(node);
        out.meshes.push_back(std::move(md));
    };
    if (mode == csg::CsgCollider::Exact) add_collider(collider.vertices, collider.indices);
    if (mode == csg::CsgCollider::Convex)
        for (const std::vector<csg::Vec3>& h : collider.hulls) {
            csg::Solid hull;
            std::string error;
            std::vector<csg::Vec3d> pts;
            for (const csg::Vec3& q : h) pts.push_back({static_cast<double>(q.x), static_cast<double>(q.y), static_cast<double>(q.z)});
            csg::Mesh hm;
            if (!csg::Solid::hull(pts, hull, error) || !hull.to_mesh(hm, error)) continue;
            std::vector<std::uint32_t> idx;
            for (const std::vector<std::uint32_t>& sm : hm.submeshes) idx.insert(idx.end(), sm.begin(), sm.end());
            add_collider(hm.positions, idx);
        }
    // normals for the collider meshes: flat enough for a collision mesh, the importer generates tangents
    for (assets::MeshData& md : out.meshes) for (assets::MeshPrimitive& p : md.primitives) if (p.uv0.empty()) p.uv0.assign(p.positions.size(), {0, 0});
    return out;
}

std::string safe_name(std::string_view n) {
    std::string out;
    for (const char c : n) out.push_back((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ? c : '_');
    return out.empty() ? std::string("greybox") : out;
}

struct CsgBakeState final : CommandState {
    std::map<std::string, core::ContentHash> baked;
};
CsgBakeState& bake_state(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("csg.baked");
    if (slot == nullptr) slot = std::make_unique<CsgBakeState>();
    return *static_cast<CsgBakeState*>(slot.get());
}

// A greybox's model as it was made, and where its entity goes once the file is an asset.
struct Baked {
    CommandArgs args;
    std::string document, path;
    scene::LocalId combine;
    csg::Mesh mesh;
    csg::CsgCombine settings;
    std::vector<std::string> meshes;
    std::size_t parts = 0, bytes = 0;
};
CommandResult place_baked(Session& s, const Baked& b) {
    if (s.document(b.document) == nullptr) return CommandResult::fail(b.path + " is written, but " + b.document + " was closed before its object was placed");
    const InDocument there(s, b.document);
    scene::Document& d = *s.active()->doc;
    const CommandArgs& a = b.args;
    const scene::LocalId id = b.combine;
    const std::string& rel = b.path;
    assets::Database* const db = s.assets();
    if (!has(d, id, kCombine)) return CommandResult::fail(rel + " is written, but its combine was deleted meanwhile");
    const scene::Entity* const ce = d.find(id);
    const auto rec = db->find_path(rel);
    if (rec == nullptr) return CommandResult::fail("the asset database did not pick up " + rel);
    for (const assets::Issue& i : db->issues()) if (i.path == rel) return CommandResult::fail("the baked model does not import: " + i.reason);
    const assets::AssetId asset = rec->id;
    // the baked entity beside the combine: re-baking replaces it under the same local and stable id
    const std::string baked_name = ce->name + " Baked";
    scene::LocalId baked;
    std::uint64_t baked_stable = 0;
    const std::vector<scene::LocalId> siblings = ce->parent.valid() ? d.find(ce->parent)->children : d.roots();
    for (const scene::LocalId sib : siblings) if (const scene::Entity* e = d.find(sib); e != nullptr && e->name == baked_name) { baked = sib; baked_stable = e->stable; }
    std::vector<scene::Command> batch;
    if (baked.valid()) batch.push_back(scene::cmd_destroy(baked));
    else { baked = a.str("baked").empty() ? d.next_id() : scene::LocalId::parse(a.str("baked")); baked_stable = a.str("baked_stable").empty() ? scene::random_stable_id() : std::strtoull(a.str("baked_stable").c_str(), nullptr, 16); }
    scene::Command create = scene::cmd_create(baked_name, ce->parent, 0xFFFFFFFFu, baked);
    create.stable = baked_stable;
    batch.push_back(create);
    const auto tr = ce->components.find("Transform");
    if (tr != ce->components.end()) batch.push_back(scene::cmd_set_component(baked, "Transform", tr->second));
    scene::LocalId child = std::max(scene::LocalId{d.next_id().value - 1}, baked);
    auto renderer = [&](std::size_t i) {
        const std::uint32_t slot = b.mesh.materials[i];
        Object mr;
        mr.emplace_back("mesh", Value(assets::AssetId::sub(asset, "mesh:" + b.meshes[i]).str()));
        if (slot < b.settings.materials.size() && b.settings.materials[slot].id != 0) mr.emplace_back("material", Value(hex(b.settings.materials[slot].id)));
        return Value(std::move(mr));
    };
    Array children;
    if (b.meshes.size() == 1) batch.push_back(scene::cmd_set_component(baked, "MeshRenderer", renderer(0)));
    else
        for (std::size_t i = 0; i < b.meshes.size(); ++i) {
            child = d.free_id(child);
            batch.push_back(scene::cmd_create(b.meshes[i], baked, 0xFFFFFFFFu, child));
            batch.push_back(scene::cmd_set_component(child, "Transform", Value(Object{})));
            batch.push_back(scene::cmd_set_component(child, "MeshRenderer", renderer(i)));
            children.emplace_back(child.str());
        }
    batch.push_back(scene::cmd_set_property(id, kCombine, "bake_path", Value(rel)));
    if (a.flag("hide", true)) batch.push_back(scene::cmd_set_component(id, "Enabled", Value(Object{{"value", Value(false)}})));
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)));
    if (!r.ok) return fail_scene(r);
    Object o;
    o.emplace_back("asset", Value(asset.str()));
    o.emplace_back("path", Value(rel));
    o.emplace_back("entity", Value(s.landed(baked).id.str()));
    Array meshes;
    for (const std::string& m : b.meshes) meshes.emplace_back(m);
    o.emplace_back("meshes", Value(std::move(meshes)));
    o.emplace_back("colliders", Value(static_cast<std::int64_t>(b.parts - b.meshes.size())));
    o.emplace_back("bytes", Value(static_cast<std::int64_t>(b.bytes)));
    o.emplace_back("hash", Value(hex(b.mesh.hash())));
    CommandResult res = CommandResult::success(Value(std::move(o)));
    Object resolved = a.params.type() == Type::Object ? a.params.as_object() : Object{};
    resolved.erase(std::remove_if(resolved.begin(), resolved.end(), [](const auto& kv) { return kv.first == "baked" || kv.first == "baked_stable"; }), resolved.end());
    resolved.emplace_back("baked", Value(baked.str()));
    resolved.emplace_back("baked_stable", Value(hex(baked_stable)));
    res.resolved = Value(std::move(resolved));
    return res;
}

CommandResult bake_cmd(Session& s, const CommandArgs& a) {
    scene::Document& d = *s.active()->doc;
    const scene::LocalId id = a.str("id").empty() ? root_combine_of(d, s.primary()) : id_arg(s, a);
    if (!has(d, id, kCombine)) return CommandResult::fail("no combine: pass id or select one");
    csg::Solid solid;
    csg::Mesh mesh;
    csg::CsgTree tree;
    std::string error;
    if (!evaluate(s, d, id, solid, mesh, tree, error)) return CommandResult::fail(error);
    if (mesh.submeshes.empty()) return CommandResult::fail("the combine is empty: nothing to bake");
    const scene::Entity* ce = d.find(id);
    const std::string name = safe_name(ce->name);
    const std::string prev_bake_path(schema::intern_text(tree.settings.bake_path));
    std::string rel = a.str("path");
    if (rel.empty()) rel = prev_bake_path;
    if (rel.empty()) rel = "csg/" + name + ".glb";
    if (rel.find("..") != std::string::npos || rel.starts_with("/")) return CommandResult::fail("path: relative to assets/, without ..");
    if (!rel.ends_with(".glb")) rel += ".glb";
    assets::Database* db = s.assets();
    if (db == nullptr) return CommandResult::fail("the project's asset database did not open");
    std::string file;
    if (std::string refusal; !db->file(rel, file, refusal)) return CommandResult::fail("path: " + refusal);
    const csg::CsgCollider mode = tree.settings.collider;
    std::vector<std::string> mesh_names;
    const assets::Model model = bake_model(mesh, csg::collider_from(solid, mesh, mode), mode, name, mesh_names);
    const std::vector<std::uint8_t> bytes = assets::save_glb(model);
    if (bytes.empty()) return CommandResult::fail("cannot write " + file);
    const std::string project_rel = "assets/" + rel;
    std::string prev_bytes;
    std::optional<core::ContentHash> before_hash;
    if (!read_guarded_file(s, project_rel, prev_bytes, before_hash, error)) return CommandResult::fail(error);
    if (before_hash.has_value()) {
        const CsgBakeState& bake = bake_state(s);
        const auto it = bake.baked.find(rel);
        const bool own_bake = !prev_bake_path.empty() && prev_bake_path == rel && (it == bake.baked.end() || it->second == *before_hash);
        if (!own_bake) {
            if (s.ask_overwrite && !s.asks_nobody()) {
                if (!s.ask_overwrite(project_rel + " was changed outside csg.bake or already exists. Keep the existing file and bake over it?"))
                    return CommandResult::fail("cancelled, " + project_rel + " was not changed");
            } else {
                return CommandResult::fail(project_rel + " was changed outside csg.bake or already exists: not written over");
            }
        }
    }
    if (const std::string busy = s.files_running(); !busy.empty()) return CommandResult::fail(busy + " still changes its files");
    (void)s.settle_open_steps(true);
    FileTransactionHost host = s.file_host();
    if (host.root == nullptr) return CommandResult::fail("no project is open");
    host.refusal = [drives = s.project()->drives()]() -> std::string { std::string away; (void)drives.there(away); return away; };
    const core::ContentHash next_hash = core::content_hash(std::span<const std::uint8_t>(bytes));
    const auto failed = std::make_shared<std::string>();
    const auto tx_out = std::make_shared<std::shared_ptr<FileTransaction>>();
    const std::string title = "Bake CSG " + ce->name;
    return looked_first(s, "csg.bake", a, "Bake " + name, [failed, tx_out, host, title, project_rel, bytes, before_hash] {
        FilePlan plan(title);
        plan.passing = false;
        plan.write(project_rel, std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()), before_hash);
        FileResult fr;
        *tx_out = FileTransaction::apply(host, std::move(plan), fr);
        if (*tx_out == nullptr) *failed = fr.text();
    }, [failed, tx_out, rel, next_hash, land = Baked{a, s.active()->name, rel, id, std::move(mesh), tree.settings, std::move(mesh_names), model.meshes.size(), bytes.size()}](Session& to) {
        if (!failed->empty()) return CommandResult::fail(*failed);
        bake_state(to).baked[rel] = next_hash;
        return import_again(to, {rel}, CommandResult::success(), [land, tx_out](Session& in, CommandResult& r) {
            r = place_baked(in, land);
            if (!r.ok && *tx_out != nullptr) (void)(*tx_out)->undo(OnChange::Replace);
        });
    });
}

CommandResult export_cmd(Session& s, const CommandArgs& a) {
    const scene::Document& d = *s.active()->doc;
    const scene::LocalId id = id_arg(s, a);
    if (!has(d, id, kCombine) && !has(d, id, kBrush)) return CommandResult::fail("no combine or brush: pass id or select one");
    std::string path = a.str("path");
    if (path.empty()) return CommandResult::fail("path: the .glb or .fbx file to write");
    const std::string_view ext = platform::extension(path);
    if (ext != ".glb" && ext != ".fbx") return CommandResult::fail("path: a .glb or .fbx file");
    csg::Solid solid;
    csg::Mesh mesh;
    csg::CsgTree tree;
    std::string error;
    if (!evaluate(s, d, id, solid, mesh, tree, error)) return CommandResult::fail(error);
    if (mesh.submeshes.empty()) return CommandResult::fail("the result is empty: nothing to export");
    const auto encoded = std::make_shared<std::vector<std::uint8_t>>();
    return answer_beside(s, a, "Export " + std::string(platform::file_name(path)), [encoded, path, glb = ext == ".glb", mesh = std::move(mesh), name = safe_name(d.find(id)->name), v = summary(solid, mesh)] {
        const assets::Model model = csg::to_model(mesh, name);
        *encoded = glb ? assets::save_glb(model) : assets::save_fbx(model);
        if (encoded->empty()) return CommandResult::fail("cannot write " + path);
        return CommandResult::success(v);
    }, [encoded, path](Session& to, CommandResult r) {
        if (!r.ok) return r;
        std::string file, why;
        if (!write_guarded_output(to, "Export CSG", path, *encoded, file, why, false)) return CommandResult::fail(why);
        r.value.set("path", Value(file));
        r.value.set("bytes", Value(static_cast<std::int64_t>(encoded->size())));
        return r;
    });
}

constexpr CommandParam kCombineCreate[] = {{"name", "string", "entity name (Greybox)", false}, {"parent", "string", "parent local id", false}, {"position", "array", "[x, y, z] in the parent's frame", false}, {"rotation", "array", "quaternion [x, y, z, w]", false}, {"index", "number", "position among the siblings (default last)", false}, {"materials", "array", "material asset ids per slot", false}, {"smoothing_angle", "number", "degrees; below 0 the shapes' normals stay", false}, {"id", "string", "local id (a replay passes the first run's)", false}, {"stable", "string", "stable id in hex (a replay passes the first run's)", false}};
constexpr CommandParam kBrushCreate[] = {{"shape", "string", "Box, Cylinder, Sphere, Cone, Wedge, Stairs or Polygon", false}, {"operation", "string", "Add, Subtract or Intersect", false}, {"parent", "string", "the combine (default: the primary's combine)", false}, {"size", "array", "[x, y, z] (see CsgBrush.size)", false}, {"position", "array", "[x, y, z] in the combine's frame", false}, {"rotation", "array", "quaternion [x, y, z, w]", false}, {"index", "number", "position in the combine order (default last)", false}, {"segments", "number", "around a cylinder, cone or sphere", false}, {"steps", "number", "steps of the stairs", false}, {"points", "array", "polygon outline [[x, z], ...]", false}, {"faces", "array", "per face group: {material, projection, space, scale, offset}", false}, {"name", "string", "entity name (the shape)", false}, {"id", "string", "local id (a replay passes the first run's)", false}, {"stable", "string", "stable id in hex (a replay passes the first run's)", false}};
constexpr CommandParam kOperation[] = {{"id", "string", "the brush (default: the primary)", false}, {"operation", "string", "Add, Subtract or Intersect", true}};
constexpr CommandParam kOrder[] = {{"id", "string", "the brush (default: the primary)", false}, {"index", "number", "the new position in the combine order", false}, {"delta", "number", "positions to move: -1 earlier, 1 later", false}};
constexpr CommandParam kSnap[] = {{"id", "string", "the brush (default: the primary)", false}, {"grid", "number", "grid step in metres (default the last one, 0.25); the viewport snaps brush drags to it", false}, {"size", "bool", "also snap the size to the grid", false}, {"target", "array", "[x, y, z] world vertex: the brush's nearest vertex moves onto it", false}};
constexpr CommandParam kCombineId[] = {{"id", "string", "the combine (default: every one, or the primary's)", false}};
constexpr CommandParam kInfo[] = {{"id", "string", "a combine, or a brush alone (default: the primary's combine)", false}};
constexpr CommandParam kCollider[] = {{"id", "string", "the combine (default: the primary's)", false}, {"mode", "string", "Exact (the triangles) or Convex (a hull per connected part)", false}};
constexpr CommandParam kBake[] = {{"id", "string", "the combine (default: the primary's)", false}, {"path", "string", "model path relative to assets/ (default the combine's bake_path, else csg/<name>.glb)", false}, {"hide", "bool", "disable the combine after baking (true)", false}, {"baked", "string", "local id of a new baked entity (a replay passes the first run's)", false}, {"baked_stable", "string", "its stable id in hex", false}};
constexpr CommandParam kExport[] = {{"id", "string", "a combine or a brush (default: the primary)", false}, {"path", "string", "the .glb or .fbx file, absolute or relative to the project", true}};
}  // namespace

void link_csg_editor_commands() noexcept { csg::link_csg_brushes(); }

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("csg.combine.create", "Create CSG Combine", "Entity", "", "creates a greybox root: its CsgBrush children combine in hierarchy order (manual 34)", kCombineCreate, &combine_create, true, true, true, None);
JAGE_EDITOR_COMMAND("csg.brush.create", "Create CSG Brush", "Entity", "", "adds a brush (box, cylinder, sphere, cone, wedge, stairs, polygon) with an operation to a combine", kBrushCreate, &brush_create, true, true, true, None);
JAGE_EDITOR_COMMAND("csg.brush.operation", "Set CSG Operation", "Entity", "", "sets a brush's operation: Add, Subtract or Intersect", kOperation, &brush_operation, true, true, true, None);
JAGE_EDITOR_COMMAND("csg.brush.order", "Move in CSG Order", "Entity", "", "moves a brush in its combine's order (the hierarchy order)", kOrder, &brush_order, true, true, true, None);
JAGE_EDITOR_COMMAND("csg.snap", "Snap Brush", "Entity", "", "snaps a brush to the grid (position, and size with size=true) or moves its nearest vertex onto a target vertex", kSnap, &snap_cmd, true, true, true, None);
JAGE_EDITOR_COMMAND("csg.rebuild", "Rebuild CSG", "Entity", "", "rebuilds the combines now and waits for the results", kCombineId, &rebuild_cmd, true, true, false, None);
JAGE_EDITOR_COMMAND("csg.info", "CSG Info", "Entity", "", "volume, area, bounds, triangles, submeshes with their material slots and the mesh hash of a combine or brush", kInfo, &info_cmd, true, true, false, None);
JAGE_EDITOR_COMMAND("csg.collider", "Generate CSG Collider", "Entity", "", "the collider from the combine's result: exact triangles or a convex hull per connected part", kCollider, &collider_cmd, true, true, true, None);
JAGE_EDITOR_COMMAND("csg.bake", "Bake CSG to Mesh", "Entity", "", "writes the combine as a static model asset (.glb with UCX_ colliders) and a MeshRenderer entity; re-baking keeps the asset id", kBake, &bake_cmd, true, true, true, None);
JAGE_EDITOR_COMMAND("csg.export", "Export CSG", "Entity", "", "writes a combine's result or a brush as .glb or .fbx", kExport, &export_cmd, true, true, false, None);
