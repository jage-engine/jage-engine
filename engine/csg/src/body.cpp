#include "jage/csg/body.hpp"
#include "jage/csg/net.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"

using CsgShapeKind = jage::csg::CsgShapeKind;
using CsgColliderMode = jage::csg::CsgColliderMode;
using CsgWhenEmpty = jage::csg::CsgWhenEmpty;
using CsgOp = jage::csg::CsgOp;
using CsgProjection = jage::csg::CsgProjection;
using CsgSpace = jage::csg::CsgSpace;
using CsgShape = jage::csg::CsgShape;
using CsgPose = jage::csg::CsgPose;
using CsgBody = jage::csg::CsgBody;
using CsgCarved = jage::csg::CsgCarved;
using CsgEmptied = jage::csg::CsgEmptied;
using CsgSplit = jage::csg::CsgSplit;
using CsgOperation = jage::csg::CsgOperation;
JAGE_ENUM(CsgShapeKind, {"Sphere", 0}, {"Box", 1}, {"Cylinder", 2}, {"Cone", 3}, {"Mesh", 4});
JAGE_ENUM(CsgColliderMode, {"Exact", 0}, {"Convex", 1}, {"Keep", 2});
JAGE_ENUM(CsgWhenEmpty, {"Destroy", 0}, {"Disable", 1}, {"Keep", 2});
JAGE_ENUM(CsgOp, {"Union", 0}, {"Subtract", 1}, {"Intersect", 2});
JAGE_ENUM(CsgProjection, {"Box", 0}, {"Triplanar", 1});
JAGE_ENUM(CsgSpace, {"Object", 0}, {"World", 1});
static const jage::schema::Registration jage_csg_uv_layout_enum{[] {
    jage::schema::register_enum("CsgUvLayout", jage::schema::EnumTraits<jage::csg::CsgUvLayout>::entries, JAGE_SCHEMA_MODULE);
}};
JAGE_STRUCT_IMPL(CsgShape, 1) {
    b.doc("a CSG shape: box size, sphere diameter in x, cylinder and cone diameter in x and height in y, or a closed mesh asset");
    JAGE_FIELD(kind);
    JAGE_FIELD(size).doc("box: size; sphere: diameter in x; cylinder and cone: diameter in x, height in y; mesh: scale");
    JAGE_FIELD(segments).range(3, 256).doc("segments around a sphere, cylinder or cone");
    JAGE_FIELD(mesh).doc("a closed mesh asset (kind Mesh)");
}
JAGE_STRUCT_IMPL(CsgPose, 1) {
    b.doc("a 3x4 pose in single precision: the three axis columns and the origin");
    JAGE_FIELD(x); JAGE_FIELD(y); JAGE_FIELD(z); JAGE_FIELD(origin);
}
JAGE_COMPONENT_IMPL(CsgBody, 2) {
    b.doc("a carvable, destructible body: repeated union, subtract and intersect at run time, collider, mass by volume, events (manual 34)");
    JAGE_FIELD(source).doc("the shape the body starts as and resets to");
    JAGE_FIELD(material).doc("material of the source's faces (slot 0)");
    JAGE_FIELD(interior_material).doc("material of the faces carving leaves (slot 1)");
    JAGE_FIELD(collider).doc("Exact: the result's triangles; Convex: a hull per connected part; Keep: the collider stays as it was");
    JAGE_FIELD(when_empty).doc("what happens when carving removes everything: Destroy, Disable or Keep the entity");
    JAGE_FIELD(projection).doc("UVs of cut faces: Box (the triangle's axis) or Triplanar (the axis of the triangle's smooth normals)");
    JAGE_FIELD(uv_space).doc("the space of the cut-face projection: Object or World");
    JAGE_FIELD(uv_layout).replicated().doc("Upright: a picture stands on a face as on an imported board, from the lower left corner of the source; Legacy: the layout from before, from the middle and mirrored top to bottom; read with the source, at the start and after a reset");
    JAGE_FIELD(uv_scale).min(1e-4).doc("metres per UV unit on cut faces");
    JAGE_FIELD(smoothing_angle).range(-1, 180).doc("degrees; faces within it share normals, below 0 the stored normals stay");
    JAGE_FIELD(density).min(0).doc("kg per cubic metre: the mass follows the remaining volume; 0 for none");
    JAGE_FIELD(min_volume).min(0).doc("a body below this volume is empty");
    JAGE_FIELD(sequence).read_only().replicated().doc("operations applied");
    JAGE_FIELD(volume).read_only().doc("the current volume in cubic metres");
    JAGE_FIELD(mass).read_only().doc("density times the current volume");
    JAGE_FIELD(parts).read_only().doc("connected components of the current solid");
}
// a body of version 1 keeps the pictures it was made with
JAGE_MIGRATION(CsgBody, 1)(jage::core::json::Value& v) { if (v.find("uv_layout") == nullptr) v.set("uv_layout", jage::core::json::Value("Legacy")); }
JAGE_EVENT_IMPL(CsgCarved, 1) { b.doc("an operation changed a CsgBody"); JAGE_FIELD(body); JAGE_FIELD(sequence); JAGE_FIELD(op); JAGE_FIELD(volume); JAGE_FIELD(removed); }
JAGE_EVENT_IMPL(CsgEmptied, 1) { b.doc("carving removed all of a CsgBody"); JAGE_FIELD(body); JAGE_FIELD(sequence); }
JAGE_EVENT_IMPL(CsgSplit, 1) { b.doc("an operation split a CsgBody into more connected parts"); JAGE_FIELD(body); JAGE_FIELD(sequence); JAGE_FIELD(parts); }
JAGE_STRUCT_IMPL(CsgOperation, 1) {
    b.doc("one logged CsgBody operation in the body's space (manual 34, \"CsgBody\")");
    JAGE_FIELD(body); JAGE_FIELD(sequence); JAGE_FIELD(op); JAGE_FIELD(shape); JAGE_FIELD(pose);
}

using CsgNetOperation = jage::csg::CsgNetOperation;
JAGE_EVENT_IMPL(CsgNetOperation, 1) {
    b.route(jage::schema::EventRoute::ServerToClients);
    b.doc("one CsgBody operation of the server's log, for the ghost it carves (manual 34, \"Networked games\")");
    JAGE_FIELD(ghost); JAGE_FIELD(sequence); JAGE_FIELD(op); JAGE_FIELD(shape); JAGE_FIELD(pose);
}

namespace jage::csg {

void link_csg_components() noexcept {}

namespace {

constexpr std::uint32_t kInterior = 1;

struct BodyState {
    Solid source, current;
    CsgShape source_shape{};                // what `source` was made from
    CsgUvLayout source_layout = CsgUvLayout::Legacy;
    Bounds box{};                           // of `source`
    double source_volume = 0;
    bool has_source = false;
    std::uint64_t lacks = 0;                // the mesh its source names, when nobody had bound it
    bool waits = false;                     // its source is not made: somebody reads that mesh
    std::shared_ptr<const detail::BodyRecord> restoring;  // what a snapshot said of it, while somebody imports a mesh of it
    std::vector<CsgOperation> log;          // applied and pending, in sequence order
    std::size_t applied = 0;                // log entries in `current`
    std::vector<detail::Run> runs;          // the jobs that applied them
    std::map<std::uint32_t, CsgOperation> held;  // remote operations past a gap
    Task task;
    std::shared_ptr<std::vector<double>> task_volumes;  // the volume after each operation of the running task
    detail::Run task_run;
    std::size_t task_end = 0;               // log size the running task covers
    Mesh mesh;
    std::uint64_t mesh_version = 0;
    CsgColliderMode mode = CsgColliderMode::Exact;  // the settings `mesh` and `collider` were built with
    float smoothing_angle = -1;
    std::shared_ptr<const ColliderShapes> collider;
    std::uint32_t parts = 1;
    bool emptied = false;
};

struct RenderEntry { Mesh mesh; std::vector<std::uint64_t> materials; std::uint64_t version = 0; };

struct Table {
    std::map<std::uint64_t, BodyState> bodies;   // by entity id: a deterministic order
    std::map<std::uint64_t, RenderEntry> render;
    std::map<std::uint64_t, std::vector<ecs::Entity>> children;  // by the entity of their render entry
    std::vector<BodyEvent> events;
    std::set<std::uint64_t> missing;  // the meshes nobody could bind, each asked for and said once
    std::uint64_t render_version = 0;
    std::uint64_t token = 0;  // unique per table: a later world at the same address gets another
};

// never destroyed: a World that outlives the statics of this file still calls release from its destructor
struct Tables {
    std::mutex mutex;
    std::unordered_map<const ecs::World*, std::unique_ptr<Table>> map;
};
Tables& tables() {
    static Tables* t = new Tables;
    return *t;
}

Table& table(ecs::World& w) {
    Tables& all = tables();
    const std::lock_guard<std::mutex> lock(all.mutex);
    std::unique_ptr<Table>& t = all.map[&w];
    if (!t) { static std::uint64_t next = 0; t = std::make_unique<Table>(); t->token = ++next; }
    return *t;
}

std::mutex g_meshes_mutex;
std::map<std::uint64_t, Solid> g_meshes;
std::map<std::uint64_t, std::uint32_t> g_mesh_reads;  // by id: the MeshReads that live
std::map<std::uint64_t, std::string> g_refused_meshes;  // why, empty once it is said
std::mutex g_binder_mutex;  // one call at a time; held without g_meshes_mutex
std::function<std::string(std::uint64_t, bool)> g_binder;
std::uint64_t g_binder_number = 0;  // under g_meshes_mutex: how often one was set

bool refused_mesh(std::uint64_t id, std::string& why) {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    const auto it = g_refused_meshes.find(id);
    if (it != g_refused_meshes.end()) why = it->second;
    return it != g_refused_meshes.end();
}

// In a world no simulation runs, whose files come beside its frames, a body nobody carved is built again once its mesh is there.
bool mesh_arrived(const BodyState& st, bool simulated) { return !simulated && st.lacks != 0 && st.log.empty() && mesh_bound(st.lacks); }

Op op_of(CsgOp o) { return o == CsgOp::Union ? Op::Union : o == CsgOp::Subtract ? Op::Subtract : Op::Intersect; }

std::string hex(std::uint64_t id) { char b[20]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(id)); return b; }

// The name its object has at run time, else its stable id, else its entity.
std::string body_text(const ecs::World& w, ecs::Entity e) {
    if (const auto* n = w.get_read<scene::EntityName>(e); n != nullptr && !n->name.empty()) return "CsgBody \"" + std::string(schema::intern_text(n->name)) + "\"";
    if (const auto* s = w.get_read<ecs::StableId>(e); s != nullptr && s->value != 0) return "CsgBody " + scene::stable_ref_text(s->value);
    return "CsgBody of entity " + std::to_string(e.index);
}

constexpr std::string_view kNoSource = "is empty and collides with nothing", kNoCut = "is cut with a mesh that cuts nothing";

// Whether a body or a cut of a simulated world waits for its mesh. One that nobody bound is asked for, and said when it does not come.
// `at_once`: what a restore asked for already, which it asks for at once.
bool awaits(Table& t, const ecs::World& w, ecs::Entity body, const CsgShape& shape, std::string_view what, std::set<std::uint64_t>* at_once = nullptr) {
    const std::uint64_t id = shape.mesh.id;
    if (shape.kind != CsgShapeKind::Mesh || mesh_bound(id) || t.missing.contains(id)) return false;
    if ((at_once == nullptr || at_once->contains(id)) && reads_mesh(id)) return true;
    if (at_once != nullptr) at_once->insert(id);
    std::string why = id == 0 ? "it names no mesh" : "the mesh " + hex(id) + " is not bound";
    if (id != 0) {
        const std::lock_guard<std::mutex> one(g_binder_mutex);
        if (!refused_mesh(id, why) && g_binder) why = g_binder(id, at_once != nullptr);
        if (mesh_bound(id)) return false;
        if (reads_mesh(id)) return true;
        if (why.empty()) (void)refused_mesh(id, why);  // the reader ended meanwhile
    }
    t.missing.insert(id);
    if (!why.empty()) core::emit(core::Severity::Warning, "csg", body_text(w, body) + " " + std::string(what) + ": " + why);
    return false;
}

Mat4d world_matrix(ecs::World& w, ecs::Entity e) {
    const scene::Mat4 m = w.has<scene::LocalToWorld>(e) ? scene::world_of(w, e) : scene::Mat4::identity();
    Mat4d r;
    for (std::size_t i = 0; i < 16; ++i) r.m[i] = static_cast<double>(m.m[i]);
    return r;
}

CutFaces cut_of(const CsgBody& b, CsgUvLayout layout) {
    CutFaces c;
    c.projection = b.projection == CsgProjection::Triplanar ? Projection::Triplanar : Projection::Box;
    c.space = b.uv_space == CsgSpace::World ? Space::World : Space::Object;
    c.scale = b.uv_scale;
    c.material = kInterior;
    c.layout = layout;
    return c;
}

// Applies log[from, to) to `s`: everything the job needs is copied in, so it touches no world state.
Solid run_ops(Solid s, std::span<const CsgOperation> ops, const detail::Run& run, const Bounds& box, std::vector<double>& volumes) {
    CutFaces cut = run.cut;
    cut.from = box;
    for (const CsgOperation& o : ops) {
        const Solid tool = shape_solid(o.shape, kInterior).transformed(pose_matrix(o.pose));
        s = carve(s, tool, op_of(o.op), cut, run.to_world);
        volumes.push_back(s.volume());
    }
    return s;
}

void build_outputs(BodyState& st, CsgColliderMode mode, float smoothing_angle) {
    std::string error;
    Mesh m;
    if (!st.current.to_mesh(m, error, smoothing_angle)) core::emit(core::Severity::Error, "csg", "CsgBody: " + error);
    st.mesh = std::move(m);
    ++st.mesh_version;
    st.mode = mode;
    st.smoothing_angle = smoothing_angle;
    const std::vector<Solid> parts = st.current.decompose();
    st.parts = static_cast<std::uint32_t>(parts.size());
    if (mode == CsgColliderMode::Keep && st.collider != nullptr) return;
    auto c = std::make_shared<ColliderShapes>();
    c->mode = mode == CsgColliderMode::Convex ? CsgColliderMode::Convex : CsgColliderMode::Exact;
    if (mode == CsgColliderMode::Convex) {
        for (const Solid& p : parts) {
            Mesh hm;
            if (!p.hull().to_mesh(hm, error)) continue;
            c->hulls.push_back(hm.positions);
        }
    } else {
        c->vertices = st.mesh.positions;
        for (const std::vector<std::uint32_t>& s : st.mesh.submeshes) c->indices.insert(c->indices.end(), s.begin(), s.end());
    }
    c->version = detail::content_of(*c);
    st.collider = std::move(c);
}

void set_source(BodyState& st, const CsgShape& shape, CsgUvLayout layout) {
    st.source_shape = shape;
    st.source_layout = layout;
    st.lacks = shape.kind == CsgShapeKind::Mesh && !mesh_bound(shape.mesh.id) ? shape.mesh.id : 0;
    st.source = shape_solid(shape, 0, layout);
    st.box = st.source.empty() ? Bounds{} : st.source.bounds();
    st.current = st.source;
    st.source_volume = st.source.volume();
    st.has_source = true;
    st.applied = 0;
    st.runs.clear();
}

bool same(const schema::Vec3& a, const schema::Vec3& b) { return std::memcmp(&a, &b, sizeof a) == 0; }
bool same(const CsgShape& a, const CsgShape& b) { return a.kind == b.kind && same(a.size, b.size) && a.segments == b.segments && a.mesh.id == b.mesh.id; }
bool same(const CsgOperation& a, const CsgOperation& b) {
    return a.op == b.op && same(a.shape, b.shape) && same(a.pose.x, b.pose.x) && same(a.pose.y, b.pose.y) && same(a.pose.z, b.pose.z) && same(a.pose.origin, b.pose.origin);
}

bool same_result(const BodyState& st, const detail::BodyRecord& r) {
    if (!st.has_source || !r.has_source || st.applied != r.applied || st.mode != r.mode || std::memcmp(&st.smoothing_angle, &r.smoothing_angle, sizeof(float)) != 0) return false;
    if (!same(st.source_shape, r.source) || st.source_layout != r.source_layout || (r.kept != nullptr && (st.collider == nullptr || st.collider->version != r.kept->version))) return false;
    return std::equal(st.runs.begin(), st.runs.end(), r.runs.begin(), r.runs.end(), [](const detail::Run& a, const detail::Run& b) { return detail::same(a, b); }) &&
           std::equal(r.log.begin(), r.log.begin() + static_cast<std::ptrdiff_t>(r.applied), st.log.begin(), [](const CsgOperation& a, const CsgOperation& b) { return same(a, b); });
}

void refresh_render(Table& t, std::uint64_t entity, const BodyState& st, const CsgBody& b) {
    RenderEntry& r = t.render[entity];
    if (r.version == st.mesh_version) return;
    r.mesh = st.mesh;
    r.materials = {b.material.id, b.interior_material.id != 0 ? b.interior_material.id : b.material.id};
    r.version = st.mesh_version;
}

bool refused(ecs::Entity body, const CsgShape& shape, const CsgPose& pose) {
    if (detail::finite(shape) && detail::finite(pose)) return false;
    core::emit(core::Severity::Error, "csg", "CsgBody " + std::to_string(body.id()) + ": an operation whose shape or pose is not finite is left out");
    return true;
}

// Whether a snapshot's body waits for the mesh of its source or of a cut it had applied.
bool awaits_record(Table& t, const ecs::World& w, ecs::Entity body, const detail::BodyRecord& r, std::set<std::uint64_t>* at_once = nullptr) {
    bool waits = awaits(t, w, body, r.source, kNoSource, at_once);
    for (std::size_t i = 0; i < r.applied; ++i) waits = awaits(t, w, body, r.log[i].shape, kNoCut, at_once) || waits;
    return waits;
}

// The result a record says: its source, then what it had applied in one job. The body has it from end_replay on, which waits for the job.
void replay(BodyState& st, const detail::BodyRecord& r) {
    set_source(st, r.source, r.source_layout);
    st.has_source = false;
    st.applied = r.applied;
    st.runs = r.runs;
    if (r.applied == 0) return;
    const auto last = r.log.begin() + static_cast<std::ptrdiff_t>(r.applied);
    st.task = submit([s = st.source, box = st.box, ops = std::vector<CsgOperation>(r.log.begin(), last), runs = r.runs] {
        Solid out = s;
        std::vector<double> volumes;
        std::size_t at = 0;
        for (const detail::Run& run : runs) {
            out = run_ops(std::move(out), std::span<const CsgOperation>(ops).subspan(at, run.operations), run, box, volumes);
            at += run.operations;
        }
        return out;
    }, "csg.body");
}
void end_replay(BodyState& st) {
    if (st.task.valid()) st.current = st.task.take();
    build_outputs(st, st.mode, st.smoothing_angle);
    st.has_source = true;
    st.restoring = nullptr;
}

}  // namespace

Solid shape_solid(const CsgShape& s, std::uint32_t material, CsgUvLayout layout) {
    const double x = static_cast<double>(s.size.x), y = static_cast<double>(s.size.y), z = static_cast<double>(s.size.z);
    const int seg = static_cast<int>(std::clamp<std::uint32_t>(s.segments, 3, 256));
    switch (s.kind) {
        case CsgShapeKind::Box: return Solid::box({x, y, z}, material, layout);
        case CsgShapeKind::Sphere: return Solid::sphere(x / 2, seg, material, layout);
        case CsgShapeKind::Cylinder: return Solid::cylinder(y, x / 2, seg, material, layout);
        case CsgShapeKind::Cone: return Solid::cone(y, x / 2, seg, material, layout);
        case CsgShapeKind::Mesh: {
            Solid m;
            if (!find_mesh(s.mesh.id, m)) return Solid();
            return m.with_material(material).transformed(Mat4d::scaling({x, y, z}));
        }
    }
    return Solid();
}

Mat4d pose_matrix(const CsgPose& p) {
    Mat4d m;
    const schema::Vec3 c[4] = {p.x, p.y, p.z, p.origin};
    for (std::size_t i = 0; i < 4; ++i) { m.m[i * 4] = static_cast<double>(c[i].x); m.m[i * 4 + 1] = static_cast<double>(c[i].y); m.m[i * 4 + 2] = static_cast<double>(c[i].z); }
    return m;
}

CsgPose pose_of(const Mat4d& m) {
    auto col = [&](std::size_t i) { return schema::Vec3{static_cast<float>(m.m[i * 4]), static_cast<float>(m.m[i * 4 + 1]), static_cast<float>(m.m[i * 4 + 2])}; };
    return CsgPose{col(0), col(1), col(2), col(3)};
}

void bind_mesh(std::uint64_t asset_id, const assets::MeshPrimitive& primitive) {
    Solid s;
    std::string error;
    if (Solid::from_primitive(primitive, 0, s, error)) { bind_mesh(asset_id, std::move(s)); return; }
    if (!mesh_refused(asset_id)) core::emit(core::Severity::Warning, "csg", "mesh " + hex(asset_id) + " is no closed solid: " + error);
}

void bind_mesh(std::uint64_t asset_id, Solid solid) {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    g_meshes[asset_id] = std::move(solid);
    g_refused_meshes.erase(asset_id);
}

bool mesh_bound(std::uint64_t asset_id) {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    return g_meshes.contains(asset_id);
}

bool refuse_mesh(std::uint64_t asset_id, std::string why) {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    return !g_meshes.contains(asset_id) && g_refused_meshes.try_emplace(asset_id, std::move(why)).second;
}

bool mesh_refused(std::uint64_t asset_id) {
    std::string why;
    return refused_mesh(asset_id, why);
}

void set_mesh_binder(std::function<std::string(std::uint64_t asset_id, bool now)> binder) {
    const std::lock_guard<std::mutex> one(g_binder_mutex);
    g_binder = std::move(binder);
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    g_refused_meshes.clear();
    ++g_binder_number;
}

MeshRead::MeshRead(std::uint64_t asset_id) : id_(asset_id), binder_(0) {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    ++g_mesh_reads[id_];
    binder_ = g_binder_number;
}
bool MeshRead::refuse(std::string why) const {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    return binder_ == g_binder_number && !g_meshes.contains(id_) && g_refused_meshes.try_emplace(id_, std::move(why)).second;
}
MeshRead::~MeshRead() {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    if (const auto it = g_mesh_reads.find(id_); --it->second == 0) g_mesh_reads.erase(it);
}

bool reads_mesh(std::uint64_t asset_id) {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    return g_mesh_reads.contains(asset_id) && !g_meshes.contains(asset_id);
}

bool awaits_mesh(ecs::World& world, ecs::Entity body) {
    Table& t = table(world);
    const auto it = t.bodies.find(body.id());
    if (it != t.bodies.end() && (it->second.waits || it->second.has_source)) return it->second.waits;
    const auto* b = world.get_read<CsgBody>(body);
    return b != nullptr && b->source.kind == CsgShapeKind::Mesh && reads_mesh(b->source.mesh.id) && scene::transforms_scheduled(world);
}

bool named_unbound_mesh(ecs::World& world, ecs::Entity body) {
    Table& t = table(world);
    const auto it = t.bodies.find(body.id());
    return it != t.bodies.end() && it->second.lacks != 0 && (scene::transforms_scheduled(world) || mesh_refused(it->second.lacks));
}

bool find_mesh(std::uint64_t asset_id, Solid& out) {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    const auto it = g_meshes.find(asset_id);
    if (it == g_meshes.end()) return false;
    out = it->second;
    return true;
}

std::uint32_t carve(ecs::World& world, ecs::Entity body, CsgOp op, const CsgShape& shape, const Mat4d& shape_to_world) {
    CsgBody* b = world.get<CsgBody>(body);
    if (b == nullptr) return 0;
    const CsgPose pose = pose_of(world_matrix(world, body).inverse() * shape_to_world);
    if (refused(body, shape, pose)) return 0;
    BodyState& st = table(world).bodies[body.id()];
    CsgOperation o;
    o.body = schema::EntityRef{body.id()};
    o.sequence = static_cast<std::uint32_t>(st.log.size()) + 1;
    o.op = op;
    o.shape = shape;
    o.pose = pose;
    st.log.push_back(o);
    return o.sequence;
}

bool apply_operation(ecs::World& world, ecs::Entity body, const CsgOperation& operation) {
    if (world.get<CsgBody>(body) == nullptr || refused(body, operation.shape, operation.pose)) return false;
    BodyState& st = table(world).bodies[body.id()];
    if (operation.sequence <= st.log.size()) return true;  // a duplicate
    st.held[operation.sequence] = operation;
    while (!st.held.empty() && st.held.begin()->first == st.log.size() + 1) {
        CsgOperation o = st.held.begin()->second;
        o.body = schema::EntityRef{body.id()};
        st.log.push_back(o);
        st.held.erase(st.held.begin());
    }
    return true;
}

void reset(ecs::World& world, ecs::Entity body) {
    Table& t = table(world);
    const auto it = t.bodies.find(body.id());
    if (it == t.bodies.end()) return;
    if (it->second.task.valid()) (void)it->second.task.take();
    it->second.log.clear();
    it->second.held.clear();
    it->second.applied = 0;
    it->second.runs.clear();
    it->second.has_source = false;
    it->second.restoring = nullptr;
    it->second.emptied = false;
}

bool has_unstarted_bodies(ecs::World& world) {
    Table& t = table(world);
    const bool simulated = scene::transforms_scheduled(world);
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<CsgBody>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            if (const auto it = t.bodies.find(ents[r].id()); it == t.bodies.end() || mesh_arrived(it->second, simulated)) return true;
        }
    }
    return false;
}

void update(ecs::World& world, bool wait) {
    JAGE_PROFILE_ZONE("csg.update", "csg");
    Table& t = table(world);
    const bool simulated = scene::transforms_scheduled(world);
    std::vector<ecs::Entity> bodies;
    {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<CsgBody>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) bodies.push_back(v.entities()[r]);
    }
    std::sort(bodies.begin(), bodies.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
    for (const ecs::Entity e : bodies) {
        if (!world.enabled(e)) { t.render.erase(e.id()); continue; }
        CsgBody& b = *world.get<CsgBody>(e);
        BodyState& st = t.bodies[e.id()];
        if (st.restoring != nullptr) {
            if (!st.task.valid()) {
                st.waits = simulated && awaits_record(t, world, e, *st.restoring);
                if (st.waits) continue;
                replay(st, *st.restoring);
            }
            if (st.task.valid() && wait) st.task.wait();
            st.waits = st.task.valid() && !st.task.done();
            if (st.waits) continue;
            end_replay(st);
        }
        if (!st.has_source || mesh_arrived(st, simulated)) {
            st.waits = simulated && awaits(t, world, e, b.source, kNoSource);
            if (st.waits) continue;
            set_source(st, b.source, b.uv_layout);
            build_outputs(st, b.collider, b.smoothing_angle);
            b.sequence = 0;
            b.volume = static_cast<float>(st.source_volume);
            b.mass = static_cast<float>(static_cast<double>(b.density) * st.source_volume);
            b.parts = st.parts;
        }
        const std::span<const CsgOperation> queued = std::span<const CsgOperation>(st.log).subspan(st.applied);
        if (!st.task.valid() && !queued.empty() && !(simulated && std::ranges::any_of(queued, [&](const CsgOperation& o) { return awaits(t, world, e, o.shape, kNoCut); }))) {
            std::vector<CsgOperation> ops(queued.begin(), queued.end());
            st.task_end = st.log.size();
            st.task_volumes = std::make_shared<std::vector<double>>();
            st.task_run = detail::Run{static_cast<std::uint32_t>(ops.size()), cut_of(b, st.source_layout), world_matrix(world, e)};
            st.task = submit([s = st.current, ops = std::move(ops), run = st.task_run, box = st.box, v = st.task_volumes] { return run_ops(s, ops, run, box, *v); }, "csg.body");
        }
        if (st.task.valid() && wait) st.task.wait();
        if (st.task.valid() && st.task.done()) {
            const double before = st.current.volume();
            const std::uint32_t parts_before = st.parts;
            st.current = st.task.take();
            st.applied = st.task_end;
            st.runs.push_back(st.task_run);
            std::string error;
            if (!st.current.valid(error)) core::emit(core::Severity::Error, "csg", "CsgBody " + std::to_string(e.id()) + ": " + error);
            build_outputs(st, b.collider, b.smoothing_angle);
            const double now = st.current.volume();
            const CsgOperation& last = st.log[st.applied - 1];
            b.sequence = last.sequence;
            b.volume = static_cast<float>(now);
            b.mass = static_cast<float>(static_cast<double>(b.density) * now);
            b.parts = st.parts;
            const std::size_t first = st.applied - st.task_volumes->size();
            double prev = before;
            for (std::size_t i = 0; i < st.task_volumes->size(); ++i) {
                const double v = (*st.task_volumes)[i];
                const CsgOperation& o = st.log[first + i];
                t.events.push_back(BodyEvent{BodyEvent::Kind::Carved, e, o.sequence, o.op, static_cast<float>(v), static_cast<float>(prev - v), st.parts});
                prev = v;
            }
            if (st.parts > parts_before && now > static_cast<double>(b.min_volume)) t.events.push_back(BodyEvent{BodyEvent::Kind::Split, e, last.sequence, last.op, static_cast<float>(now), 0, st.parts});
            if (now <= static_cast<double>(b.min_volume) && !st.emptied) {
                st.emptied = true;
                t.events.push_back(BodyEvent{BodyEvent::Kind::Emptied, e, last.sequence, last.op, 0, 0, 0});
                if (b.when_empty == CsgWhenEmpty::Destroy) { t.bodies.erase(e.id()); t.render.erase(e.id()); ecs::destroy_subtree(world, e); continue; }
                if (b.when_empty == CsgWhenEmpty::Disable) world.set_enabled(e, false);
            }
        }
        refresh_render(t, e.id(), st, b);
    }
    // bodies whose entity is gone
    for (auto it = t.bodies.begin(); it != t.bodies.end();) {
        if (std::binary_search(bodies.begin(), bodies.end(), ecs::Entity::from_id(it->first), [](ecs::Entity a, ecs::Entity c) { return a.id() < c.id(); })) ++it;
        else { if (it->second.task.valid()) (void)it->second.task.take(); t.render.erase(it->first); it = t.bodies.erase(it); }
    }
}

void release(ecs::World& world) {
    Tables& all = tables();
    std::unique_ptr<Table> gone;
    {
        const std::lock_guard<std::mutex> lock(all.mutex);
        const auto it = all.map.find(&world);
        if (it == all.map.end()) return;
        gone = std::move(it->second);
        all.map.erase(it);
    }
    for (auto& [id, st] : gone->bodies) if (st.task.valid()) (void)st.task.take();
}

const Mesh* body_mesh(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity body, std::uint64_t* version) {
    Table& t = table(world);
    const auto it = t.bodies.find(body.id());
    if (it == t.bodies.end() || !it->second.has_source) return nullptr;
    if (version != nullptr) *version = it->second.mesh_version;
    return &it->second.mesh;
}

const ColliderShapes* body_collider(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity body) {
    Table& t = table(world);
    const auto it = t.bodies.find(body.id());
    return it == t.bodies.end() || !it->second.has_source ? nullptr : it->second.collider.get();
}

std::shared_ptr<const ColliderShapes> shared_collider(ecs::World& world, ecs::Entity entity) {
    if (!world.has<CsgBody>(entity)) return detail::shared_combine_collider(world, entity);
    Table& t = table(world);
    const auto it = t.bodies.find(entity.id());
    return it == t.bodies.end() || !it->second.has_source ? nullptr : it->second.collider;
}

std::vector<CsgOperation> operations(ecs::World& world, ecs::Entity body) {
    Table& t = table(world);
    const auto it = t.bodies.find(body.id());
    return it == t.bodies.end() ? std::vector<CsgOperation>{} : it->second.log;
}

std::vector<CsgOperation> operations_after(ecs::World& world, ecs::Entity body, std::uint32_t sequence) {
    Table& t = table(world);
    const auto it = t.bodies.find(body.id());
    if (it == t.bodies.end() || sequence >= it->second.log.size()) return {};
    return std::vector<CsgOperation>(it->second.log.begin() + static_cast<std::ptrdiff_t>(sequence), it->second.log.end());
}

std::uint64_t result_hash(ecs::World& world, ecs::Entity body) {
    const Mesh* m = body_mesh(world, body);
    return m == nullptr ? 0 : m->hash();
}

std::vector<BodyEvent> take_events(ecs::World& world) {
    Table& t = table(world);
    std::vector<BodyEvent> out = std::move(t.events);
    t.events.clear();
    return out;
}

void set_render_mesh(ecs::World& world, ecs::Entity entity, Mesh mesh, std::vector<std::uint64_t> slot_materials) {
    Table& t = table(world);
    RenderEntry& r = t.render[entity.id()];
    r.mesh = std::move(mesh);
    r.materials = std::move(slot_materials);
    r.version = ++t.render_version;
}

void clear_render_mesh(ecs::World& world, ecs::Entity entity) { table(world).render.erase(entity.id()); }

std::vector<ecs::Entity>& render_children(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity entity) { return table(world).children[entity.id()]; }

void prune_render_children(ecs::World& world) {
    Table& t = table(world);
    for (auto it = t.children.begin(); it != t.children.end();) {
        if (t.render.contains(it->first) && world.alive(ecs::Entity::from_id(it->first))) { ++it; continue; }
        for (const ecs::Entity c : it->second) if (world.alive(c)) world.destroy(c);
        it = t.children.erase(it);
    }
}

std::uint64_t render_token(ecs::World& world) { return table(world).token; }

bool render_token_alive(std::uint64_t token) {
    Tables& all = tables();
    const std::lock_guard<std::mutex> lock(all.mutex);
    for (const auto& [w, t] : all.map) if (t->token == token) return true;
    return false;
}

std::vector<std::pair<ecs::Entity, RenderMesh>> render_meshes(ecs::World& world) {
    Table& t = table(world);
    std::vector<std::pair<ecs::Entity, RenderMesh>> out;
    for (const auto& [id, r] : t.render) out.push_back({ecs::Entity::from_id(id), RenderMesh{&r.mesh, r.materials, r.version}});
    return out;
}

namespace detail {

bool same(const Run& a, const Run& b) noexcept {
    return a.operations == b.operations && a.cut.projection == b.cut.projection && a.cut.space == b.cut.space && a.cut.material == b.cut.material && a.cut.layout == b.cut.layout &&
           std::memcmp(&a.cut.scale, &b.cut.scale, sizeof a.cut.scale) == 0 && std::memcmp(&a.cut.offset, &b.cut.offset, sizeof a.cut.offset) == 0 &&
           std::memcmp(a.to_world.m.data(), b.to_world.m.data(), sizeof a.to_world.m) == 0;
}

std::uint64_t content_of(const ColliderShapes& c) noexcept {
    const auto add = [](std::uint64_t h, const auto& list) { return core::xxh64(list.data(), list.size() * sizeof(list[0]), core::hash_combine(h, list.size())); };
    std::uint64_t h = add(add(static_cast<std::uint64_t>(c.mode), c.vertices), c.indices);
    for (const std::vector<Vec3>& hull : c.hulls) h = add(h, hull);
    return h != 0 ? h : 1;
}

bool finite(const CsgShape& s) noexcept { return std::isfinite(s.size.x) && std::isfinite(s.size.y) && std::isfinite(s.size.z); }
bool finite(const CsgPose& p) noexcept {
    const schema::Vec3 v[4] = {p.x, p.y, p.z, p.origin};
    return std::all_of(std::begin(v), std::end(v), [](const schema::Vec3& c) { return std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(c.z); });
}

bool has_components(ecs::World& world) {
    for (const ecs::TypeId type : {ecs::type_id<CsgBody>(), ecs::type_id<CsgCombine>()}) {
        ecs::Query q(world, ecs::QueryDesc{{type}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) if (v.count != 0) return true;
    }
    return false;
}

std::vector<BodyRecord> body_records(ecs::World& world) {
    std::vector<BodyRecord> out;
    for (const auto& [id, st] : table(world).bodies) {
        const ecs::Entity e = ecs::Entity::from_id(id);
        if (!world.alive(e) || !world.has<CsgBody>(e)) continue;
        BodyRecord r;
        if (st.restoring != nullptr) {
            r = *st.restoring;
            r.held.clear();
        } else {
            r.has_source = st.has_source;
            r.source = st.source_shape;
            r.source_layout = st.source_layout;
            r.applied = static_cast<std::uint32_t>(st.applied);
            r.runs = st.runs;
            r.mode = st.mode;
            r.smoothing_angle = st.smoothing_angle;
            if (!st.has_source || st.mode == CsgColliderMode::Keep) r.kept = st.collider;
        }
        r.entity = id;
        r.emptied = st.emptied;
        r.log = st.log;
        for (const auto& [sequence, o] : st.held) r.held.push_back(o);
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<BodyEvent> pending_events(ecs::World& world) { return table(world).events; }

void restore_bodies(ecs::World& world, std::vector<BodyRecord> records, std::vector<BodyEvent> events) {
    Table& t = table(world);
    std::map<std::uint64_t, BodyState> was = std::move(t.bodies);
    t.bodies.clear();
    for (auto& [id, st] : was) if (st.task.valid()) (void)st.task.take();
    std::vector<std::uint64_t> replayed;
    std::set<std::uint64_t> asked;
    const bool simulated = scene::transforms_scheduled(world);
    for (BodyRecord& r : records) {
        const ecs::Entity e = ecs::Entity::from_id(r.entity);
        if (!world.alive(e) || !world.has<CsgBody>(e)) continue;
        BodyState& st = t.bodies[r.entity];
        const auto old = was.find(r.entity);
        const bool stays = old != was.end() && same_result(old->second, r);
        if (stays) st = std::move(old->second);
        else if (old != was.end()) st.mesh_version = old->second.mesh_version;
        if (!stays) {
            st.source_shape = r.source;
            st.source_layout = r.source_layout;
            st.mode = r.mode;
            st.smoothing_angle = r.smoothing_angle;
            st.collider = r.kept;
        }
        if (!stays && r.has_source) {
            st.waits = simulated && awaits_record(t, world, e, r, &asked);
            if (st.waits) st.restoring = std::make_shared<const BodyRecord>(r);
            else {
                replay(st, r);
                replayed.push_back(r.entity);
            }
        }
        st.log = std::move(r.log);
        st.held.clear();
        for (CsgOperation& h : r.held) { const std::uint32_t sequence = h.sequence; st.held.emplace(sequence, std::move(h)); }
        st.emptied = r.emptied;
    }
    for (const std::uint64_t id : replayed) end_replay(t.bodies.find(id)->second);
    for (const auto& [id, st] : was) if (!t.bodies.contains(id)) t.render.erase(id);
    for (const auto& [id, st] : t.bodies) {
        const ecs::Entity e = ecs::Entity::from_id(id);
        if (st.has_source && world.enabled(e)) refresh_render(t, id, st, *world.get_read<CsgBody>(e));
        else t.render.erase(id);
    }
    t.events = std::move(events);
}

}  // namespace detail
}  // namespace jage::csg

JAGE_SYSTEM("csg.bodies", "csg") {
    s.group(jage::schema::SystemGroup::LateSimulation).writes<CsgBody>().doc("runs the queued CsgBody operations as jobs and writes mesh, collider, volume, mass and events (manual 34)");
}

namespace jage::csg {
namespace {
// every Simulation runs the CsgBody system once per step, late, so a step's carves land in its own late phase
std::shared_ptr<void> attach(sim::Simulation& simulation) {
    sim::System s = sim::declared("csg.bodies");
    s.main = [](ecs::World& w, const sim::Tick&, void*) { update(w, scripting::fixed_clock()); };
    std::string error;
    if (simulation.add(std::move(s), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "csg", "csg.bodies: " + error); return nullptr; }
    // the tables go with the simulation's world, so a later world at the same address starts empty
    return std::shared_ptr<void>(new int(0), [w = &simulation.world()](int* p) { release(*w); delete p; });
}
}  // namespace
}  // namespace jage::csg

static const jage::schema::Registration jage_csg_registration{[] { jage::sim::register_world_systems(&jage::csg::attach); }};
// a world destroyed without a Simulation to end its tables takes them along
static const jage::schema::Registration jage_csg_world_hook{[] { jage::ecs::on_world_destroy(&jage::csg::release); jage::csg::detail::register_snapshot(); }};
