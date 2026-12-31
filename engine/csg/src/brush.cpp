#include "jage/csg/brush.hpp"
#include "faces.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"

using CsgBrushShape = jage::csg::CsgBrushShape;
using CsgBrushOp = jage::csg::CsgBrushOp;
using CsgCollider = jage::csg::CsgCollider;
using CsgUv = jage::csg::CsgUv;
using CsgUvSpace = jage::csg::CsgUvSpace;
using CsgFace = jage::csg::CsgFace;
using CsgCombine = jage::csg::CsgCombine;
using CsgBrush = jage::csg::CsgBrush;
JAGE_ENUM(CsgBrushShape, {"Box", 0}, {"Cylinder", 1}, {"Sphere", 2}, {"Cone", 3}, {"Wedge", 4}, {"Stairs", 5}, {"Polygon", 6});
JAGE_ENUM(CsgBrushOp, {"Add", 0}, {"Subtract", 1}, {"Intersect", 2});
JAGE_ENUM(CsgCollider, {"None", 0}, {"Exact", 1}, {"Convex", 2});
JAGE_ENUM(CsgUv, {"Shape", 0}, {"Box", 1}, {"Triplanar", 2});
JAGE_ENUM(CsgUvSpace, {"Object", 0}, {"World", 1});
JAGE_STRUCT_IMPL(CsgFace, 1) {
    b.doc("a brush face group: its material slot in the combine's list and its UV projection");
    JAGE_FIELD(material).range(0, 255).doc("material slot: an index into the combine's materials");
    JAGE_FIELD(projection).doc("Shape: the primitive's own UVs in metres; Box: the face's dominant axis; Triplanar: the axis of the triangle's smooth normals");
    JAGE_FIELD(space).doc("the space of a Box or Triplanar projection: Object (the brush's) or World");
    JAGE_FIELD(scale).min(1e-4).doc("metres per UV unit");
    JAGE_FIELD(offset).doc("added to the UVs after the scale");
}
JAGE_COMPONENT_IMPL(CsgCombine, 2) {
    b.doc("the root of a greybox: its CsgBrush children combine in hierarchy order into one mesh (manual 34, \"Greybox brushes\")");
    JAGE_FIELD(operation).doc("what a combine nested in another combine applies: Add, Subtract or Intersect");
    JAGE_FIELD(smoothing_angle).range(-1, 180).doc("degrees; faces within it share normals, below 0 the shapes' normals stay (the root combine's apply)");
    JAGE_FIELD(collider).doc("collider from the result: None, Exact (the triangles) or Convex (a hull per connected part); the root combine's applies");
    JAGE_FIELD(materials).doc("material per slot; a face's material indexes this list (the root combine's list)");
    JAGE_FIELD(uv).doc("material and UV projection of the faces without their own entry (the root combine's)");
    JAGE_FIELD(uv_layout).doc("Upright: a picture stands on a face as on an imported board, from the lower left corner; Legacy: the layout of scenes from before, from the middle and mirrored top to bottom (the root combine's)");
    JAGE_FIELD(bake_path).doc("the static mesh csg.bake writes, relative to assets/ (default csg/<name>.glb)");
}
// a greybox of version 1 keeps the pictures it was made with
JAGE_MIGRATION(CsgCombine, 1)(jage::core::json::Value& v) { if (v.find("uv_layout") == nullptr) v.set("uv_layout", jage::core::json::Value("Legacy")); }
JAGE_COMPONENT_IMPL(CsgBrush, 1) {
    b.doc("a greybox brush: a shape that adds to, subtracts from or intersects the result of its combine so far (manual 34)");
    JAGE_FIELD(shape).doc("Box, Cylinder, Sphere, Cone, Wedge (slope rising to +z), Stairs (rising to +z) or Polygon (an extruded outline)");
    JAGE_FIELD(operation).doc("Add, Subtract or Intersect, applied to the result of the siblings before it");
    JAGE_FIELD(size).min(1e-3).doc("box, wedge, stairs: size; sphere: diameter in x; cylinder, cone: diameter in x, height in y; polygon: height in y");
    JAGE_FIELD(segments).range(3, 128).doc("segments around a cylinder, cone or sphere");
    JAGE_FIELD(steps).range(1, 64).doc("steps of the stairs");
    JAGE_FIELD(points).doc("polygon: the outline on the xz floor, extruded along +y by size.y");
    JAGE_FIELD(faces).doc("per face group (box and stairs +x -x +y -y +z -z; wedge +x -x slope bottom back; cylinder, cone, polygon side top bottom)");
}

namespace jage::csg {

void link_csg_brushes() noexcept {}

namespace {

constexpr double kEps = 1e-9;
constexpr double kPi = 3.14159265358979323846;

double dot(const Vec3d& a, const Vec3d& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3d sub(const Vec3d& a, const Vec3d& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3d cross(const Vec3d& a, const Vec3d& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3d d3(const Vec3& v) { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }
float f(double v) { return static_cast<float>(v); }

// The face group of a triangle by its geometric normal in the brush's frame.
std::uint32_t group_of(CsgBrushShape shape, const Vec3d& n) {
    const double ax = std::fabs(n.x), ay = std::fabs(n.y), az = std::fabs(n.z);
    switch (shape) {
        case CsgBrushShape::Sphere: return 0;
        case CsgBrushShape::Cylinder: case CsgBrushShape::Cone: case CsgBrushShape::Polygon:
            if (ay > 1 - 1e-6) return n.y > 0 ? 1 : 2;  // caps are exactly axial, a flat cone's sides are not
            return 0;
        case CsgBrushShape::Wedge:
            if (ax >= 0.5) return n.x > 0 ? 0 : 1;
            if (n.y < -0.5) return 3;
            if (n.z > 0.5) return 4;
            return 2;
        case CsgBrushShape::Box: case CsgBrushShape::Stairs:
            if (ax >= ay && ax >= az) return n.x > 0 ? 0 : 1;
            if (ay >= az) return n.y > 0 ? 2 : 3;
            return n.z > 0 ? 4 : 5;
    }
    return 0;
}

// Planar UVs of the Legacy layout on the dominant axis of n, v upwards.
void project(const Vec3d& p, const Vec3d& n, double& u, double& v) {
    const double ax = std::fabs(n.x), ay = std::fabs(n.y), az = std::fabs(n.z);
    if (ax >= ay && ax >= az) { u = n.x > 0 ? -p.z : p.z; v = p.y; }
    else if (ay >= az) { u = p.x; v = n.y > 0 ? -p.z : p.z; }
    else { u = n.z > 0 ? p.x : -p.x; v = p.y; }
}

bool primitive(const CsgBrush& b, Solid& out, std::string& error) {
    const double x = static_cast<double>(b.size.x), y = static_cast<double>(b.size.y), z = static_cast<double>(b.size.z);
    const int seg = static_cast<int>(std::clamp<std::uint32_t>(b.segments, 3, 128));
    if (!(x > 0) || !(y > 0) || !(z > 0)) { error = "a brush size must be positive on every axis"; return false; }
    switch (b.shape) {
        case CsgBrushShape::Box: out = Solid::box({x, y, z}); break;
        case CsgBrushShape::Cylinder: out = Solid::cylinder(y, x / 2, seg); break;
        case CsgBrushShape::Sphere: out = Solid::sphere(x / 2, seg); break;
        case CsgBrushShape::Cone: out = Solid::cone(y, x / 2, seg); break;
        case CsgBrushShape::Wedge: out = Solid::wedge({x, y, z}); break;
        case CsgBrushShape::Stairs: out = Solid::stairs({x, y, z}, static_cast<int>(std::clamp<std::uint32_t>(b.steps, 1, 64))); break;
        case CsgBrushShape::Polygon: {
            if (b.points.size() < 3) { error = "a polygon brush needs at least three points"; return false; }
            std::vector<std::vector<std::array<double, 2>>> rings(1);
            for (const schema::Vec2& p : b.points) rings[0].push_back({static_cast<double>(p.x), static_cast<double>(p.y)});
            return Solid::extrusion(rings, y, 0, out, error);
        }
    }
    return out.valid(error);
}

Vec3d opposite(const Vec3d& v) { return {-v.x, -v.y, -v.z}; }

// The side of a cylinder or cone and the whole sphere: their own UVs run around the axis, from the seam at +x towards +z.
bool goes_around(CsgBrushShape shape, std::uint32_t group) {
    return shape == CsgBrushShape::Sphere || ((shape == CsgBrushShape::Cylinder || shape == CsgBrushShape::Cone) && group == 0);
}

// The Upright layout of one brush: metres to the right of and above the corner a picture starts at, as one looks at the face.
struct Upright {
    CsgBrushShape shape = CsgBrushShape::Box;
    bool cut = false;
    double around = 0;  // the length of the way around
    Bounds whole{};     // of the shape, in the brush's frame

    void place(const CsgFace& face, std::uint32_t group, const Vec3d& p, const Vec3d& axis, const Vec2& own, const Mat4d& to_world, double& right, double& up) const {
        if (face.projection == CsgUv::Shape && goes_around(shape, group)) {
            const double along = static_cast<double>(own.x);
            right = cut ? along : around - along;
            up = shape == CsgBrushShape::Sphere ? static_cast<double>(own.y) : p.y - whole.min.y;
            return;
        }
        const bool world = face.projection != CsgUv::Shape && face.space == CsgUvSpace::World;
        const Vec3d look = world ? to_world.direction(axis) : axis;
        detail::FaceAxes at = detail::face_axes(cut ? opposite(look) : look);
        // up the slope is up, also where it is flat enough to count as a floor
        if (face.projection == CsgUv::Shape && shape == CsgBrushShape::Wedge && group == 2) at = {{cut ? 1.0 : -1.0, 0, 0}, std::fabs(axis.y) >= std::fabs(axis.z) ? Vec3d{0, 0, 1} : Vec3d{0, 1, 0}};
        const Bounds from = world ? Bounds{} : whole;
        const Vec3d q = world ? to_world.point(p) : p;
        right = detail::from_side(from, at.right, q);
        up = detail::from_side(from, at.up, q);
    }
};

// The box around a shape; around a round one also where its segments leave a gap.
Bounds box_of(const CsgBrush& brush, const Mesh& m) {
    Bounds b;
    for (std::size_t i = 0; i < m.positions.size(); ++i) {
        const Vec3d p = d3(m.positions[i]);
        if (i == 0) b = {p, p};
        b.min = {std::min(b.min.x, p.x), std::min(b.min.y, p.y), std::min(b.min.z, p.z)};
        b.max = {std::max(b.max.x, p.x), std::max(b.max.y, p.y), std::max(b.max.z, p.z)};
    }
    if (goes_around(brush.shape, 0)) {
        const double r = static_cast<double>(brush.size.x) / 2;
        b.min.x = b.min.z = -r;
        b.max.x = b.max.z = r;
    }
    return b;
}

void write(std::vector<std::uint8_t>& out, const void* p, std::size_t n) { const auto* b = static_cast<const std::uint8_t*>(p); out.insert(out.end(), b, b + n); }
template <typename T> void put(std::vector<std::uint8_t>& out, const T& v) { write(out, &v, sizeof v); }
void put_face(std::vector<std::uint8_t>& out, const CsgFace& fc) { put(out, fc.material); put(out, fc.projection); put(out, fc.space); put(out, fc.scale); put(out, fc.offset.x); put(out, fc.offset.y); }
void put_node(std::vector<std::uint8_t>& out, const CsgNode& n) {
    put(out, n.combine); put(out, n.operation);
    for (const double d : n.local.m) put(out, d);
    for (const double d : n.world.m) put(out, d);
    if (!n.combine) {
        const CsgBrush& b = n.brush;
        put(out, b.shape); put(out, b.operation); put(out, b.size.x); put(out, b.size.y); put(out, b.size.z); put(out, b.segments); put(out, b.steps);
        put(out, static_cast<std::uint64_t>(b.points.size()));
        for (const schema::Vec2& p : b.points) { put(out, p.x); put(out, p.y); }
        put(out, static_cast<std::uint64_t>(b.faces.size()));
        for (const CsgFace& fc : b.faces) put_face(out, fc);
    }
    put(out, static_cast<std::uint64_t>(n.children.size()));
    for (const CsgNode& c : n.children) put_node(out, c);
}

Op op_of(CsgBrushOp o) { return o == CsgBrushOp::Add ? Op::Union : o == CsgBrushOp::Subtract ? Op::Subtract : Op::Intersect; }

// Contiguous runs of one operation fold through batch.
Solid fold(Solid start, bool has_start, const std::vector<CsgNode>& children, const CsgFace& defaults, BrushPictures pictures) {
    auto eval_child = [&](const CsgNode& c, Solid& out, bool subtracted) -> bool {
        const BrushPictures inner{pictures.layout, pictures.cut != subtracted};
        if (c.combine) {
            JAGE_PROFILE_ZONE("csg.combine.evaluate", "csg");
            out = fold(Solid(), false, c.children, defaults, inner).transformed(c.local);
            return true;
        }
        std::string error;
        Solid own;
        if (!brush_solid(c.brush, defaults, c.world, own, error, inner)) {
            core::emit(core::Severity::Warning, "csg", "brush " + std::to_string(c.entity) + ": " + error);
            return false;
        }
        out = fold(own, true, c.children, defaults, inner).transformed(c.local);
        return true;
    };
    Solid acc = std::move(start);
    bool have = has_start;
    std::size_t i = 0;
    while (i < children.size()) {
        if (!have) {
            Solid first;
            if (!eval_child(children[i++], first, false)) continue;
            std::vector<Solid> run;
            run.push_back(std::move(first));
            while (i < children.size() && children[i].operation == CsgBrushOp::Add) {
                Solid s;
                if (eval_child(children[i++], s, false)) run.push_back(std::move(s));
            }
            acc = run.size() == 1 ? std::move(run[0]) : run.size() == 2 ? boolean(run[0], run[1], Op::Union) : batch(run, Op::Union);
            have = true;
            continue;
        }
        const CsgBrushOp run_op = children[i].operation;
        std::vector<Solid> run;
        run.push_back(std::move(acc));
        while (i < children.size() && children[i].operation == run_op) {
            Solid s;
            if (eval_child(children[i++], s, run_op == CsgBrushOp::Subtract)) run.push_back(std::move(s));
        }
        const Op op = op_of(run_op);
        acc = run.size() == 1 ? std::move(run[0]) : run.size() == 2 ? boolean(run[0], run[1], op) : batch(run, op);
    }
    return have ? acc : Solid();
}

const schema::RefCodec& codec() { return scene::scene_ref_codec(); }

template <typename T>
bool read_component(const scene::Document& doc, scene::LocalId id, std::string_view type, T& out) {
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return false;
    const auto it = e->components.find(std::string(type));
    if (it == e->components.end()) return false;
    const schema::Type* st = schema::find_type(type);
    if (st == nullptr) return false;
    std::vector<schema::Issue> issues;
    out = T{};
    (void)schema::from_json(*st, it->second, &out, issues, codec());
    return true;
}

bool enabled_in(const scene::Document& doc, scene::LocalId id) {
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return false;
    const auto it = e->components.find("Enabled");
    const core::json::Value* v = it != e->components.end() ? it->second.find("value") : nullptr;
    return v == nullptr || v->type() != core::json::Type::Bool || v->as_bool();
}

Mat4d local_of(const scene::Document& doc, scene::LocalId id) {
    scene::Transform t;
    (void)read_component(doc, id, schema::StructTraits<scene::Transform>::name, t);
    return to_mat4d(scene::local_matrix(t));
}

bool node_from_document(const scene::Document& doc, scene::LocalId id, CsgNode& n, int depth) {
    if (depth > 64 || (depth > 0 && !enabled_in(doc, id))) return false;  // the root evaluates when asked, disabled or not
    CsgCombine c;
    const bool is_combine = read_combine(doc, id, c);
    const bool is_brush = !is_combine && read_brush(doc, id, n.brush);
    if (!is_combine && !is_brush) return false;
    n.combine = is_combine;
    n.operation = is_combine ? c.operation : n.brush.operation;
    n.local = local_of(doc, id);
    n.world = to_mat4d(scene::document_world_matrix(doc, id));
    n.entity = id.value;
    for (const scene::LocalId child : doc.find(id)->children) {
        CsgNode cn;
        if (node_from_document(doc, child, cn, depth + 1)) n.children.push_back(std::move(cn));
    }
    return true;
}

bool node_from_world(ecs::World& w, ecs::Entity e, CsgNode& n, int depth, const scene::Mat4& parent_world) {
    if (depth > 64 || !w.alive(e) || (depth > 0 && !w.enabled(e))) return false;
    const CsgCombine* c = w.get_read<CsgCombine>(e);
    const CsgBrush* b = c == nullptr ? w.get_read<CsgBrush>(e) : nullptr;
    if (c == nullptr && b == nullptr) return false;
    n.combine = c != nullptr;
    if (b != nullptr) n.brush = *b;
    n.operation = c != nullptr ? c->operation : b->operation;
    const scene::AffineTransform* a = w.get_read<scene::AffineTransform>(e);
    const scene::Transform* t = a == nullptr ? w.get_read<scene::Transform>(e) : nullptr;
    const scene::Mat4 local = a != nullptr ? scene::local_matrix(*a) : scene::local_matrix(t != nullptr ? *t : scene::Transform{});
    const scene::Mat4 world = depth == 0 ? scene::world_matrix(w, e) : parent_world * local;
    n.local = to_mat4d(local);
    n.world = to_mat4d(world);
    n.entity = e.id();
    for (const schema::EntityRef& r : ecs::children_of(w, e)) {
        CsgNode cn;
        if (node_from_world(w, ecs::Entity::from_id(r.id), cn, depth + 1, world)) n.children.push_back(std::move(cn));
    }
    return true;
}

}  // namespace

Mat4d to_mat4d(const scene::Mat4& m) noexcept {
    Mat4d r;
    for (std::size_t i = 0; i < 16; ++i) r.m[i] = static_cast<double>(m.m[i]);
    return r;
}

std::uint32_t face_count(CsgBrushShape shape) noexcept {
    switch (shape) {
        case CsgBrushShape::Box: case CsgBrushShape::Stairs: return 6;
        case CsgBrushShape::Wedge: return 5;
        case CsgBrushShape::Cylinder: case CsgBrushShape::Cone: case CsgBrushShape::Polygon: return 3;
        case CsgBrushShape::Sphere: return 1;
    }
    return 1;
}

const char* face_name(CsgBrushShape shape, std::uint32_t face) noexcept {
    static const char* const box[] = {"+x", "-x", "+y", "-y", "+z", "-z"};
    static const char* const wedge[] = {"+x", "-x", "slope", "bottom", "back"};
    static const char* const round[] = {"side", "top", "bottom"};
    if (face >= face_count(shape)) return "";
    switch (shape) {
        case CsgBrushShape::Box: case CsgBrushShape::Stairs: return box[face];
        case CsgBrushShape::Wedge: return wedge[face];
        case CsgBrushShape::Sphere: return "surface";
        default: return round[face];
    }
}

namespace {

// The primitive `prim` of a brush with its face groups; `whole`: the box its pictures start from, null for the shape's own.
bool faces_of(const Solid& prim, const CsgBrush& b, const CsgFace& defaults, const Mat4d& to_world, BrushPictures pictures, const Bounds* whole, Mesh& out, std::string& error) {
    Mesh src;
    if (!prim.to_mesh(src, error)) return false;
    const std::uint32_t groups = face_count(b.shape);
    const bool upright = pictures.layout == CsgUvLayout::Upright;
    Upright laid;
    if (upright) laid = {b.shape, pictures.cut, 2 * kPi * (static_cast<double>(b.size.x) / 2), whole != nullptr ? *whole : box_of(b, src)};
    out = Mesh{};
    std::vector<std::vector<std::uint32_t>> by_group(groups);
    for (const std::vector<std::uint32_t>& sm : src.submeshes)
        for (std::size_t t = 0; t + 2 < sm.size(); t += 3) {
            const Vec3d p0 = d3(src.positions[sm[t]]), p1 = d3(src.positions[sm[t + 1]]), p2 = d3(src.positions[sm[t + 2]]);
            Vec3d n = cross(sub(p1, p0), sub(p2, p0));
            const double len = std::sqrt(dot(n, n));
            if (len > kEps) n = {n.x / len, n.y / len, n.z / len};
            const std::uint32_t g = std::min(group_of(b.shape, n), groups - 1);
            const CsgFace& face = g < b.faces.size() ? b.faces[g] : defaults;
            const double s = face.scale > 0 ? static_cast<double>(face.scale) : 1.0;
            const Vec3d n_world = to_world.direction(n);
            // Triplanar: one axis per triangle from its smooth normals' mean, so a boolean that cuts it interpolates one planar map
            Vec3d smooth{0, 0, 0};
            for (std::size_t c = 0; c < 3; ++c) { const std::uint32_t vi = sm[t + c]; const Vec3d vn = vi < src.normals.size() ? d3(src.normals[vi]) : n; smooth = {smooth.x + vn.x, smooth.y + vn.y, smooth.z + vn.z}; }
            if (std::sqrt(dot(smooth, smooth)) < kEps) smooth = n;
            for (int c = 0; c < 3; ++c) {
                const std::uint32_t vi = sm[t + static_cast<std::size_t>(c)];
                const Vec3d p = d3(src.positions[vi]);
                const Vec2 uv = vi < src.uv0.size() ? src.uv0[vi] : Vec2{0, 0};
                double u = 0, v = 0;
                if (upright) {
                    laid.place(face, g, p, face.projection == CsgUv::Triplanar ? smooth : n, uv, to_world, u, v);
                    v = s - v;
                } else if (face.projection == CsgUv::Shape) {
                    u = static_cast<double>(uv.x);
                    v = static_cast<double>(uv.y);
                } else {
                    const bool world = face.space == CsgUvSpace::World;
                    const Vec3d q = world ? to_world.point(p) : p;
                    const Vec3d axis = face.projection == CsgUv::Triplanar ? (world ? to_world.direction(smooth) : smooth) : (world ? n_world : n);
                    project(q, axis, u, v);
                }
                by_group[g].push_back(static_cast<std::uint32_t>(out.positions.size()));
                out.positions.push_back(src.positions[vi]);
                out.normals.push_back(vi < src.normals.size() ? src.normals[vi] : Vec3{f(n.x), f(n.y), f(n.z)});
                out.uv0.push_back({f(u / s + static_cast<double>(face.offset.x)), f(v / s + static_cast<double>(face.offset.y))});
            }
        }
    // submeshes by slot: groups that share a slot share a submesh
    std::map<std::uint32_t, std::vector<std::uint32_t>> by_slot;
    for (std::uint32_t g = 0; g < groups; ++g) {
        if (by_group[g].empty()) continue;
        const std::uint32_t slot = (g < b.faces.size() ? b.faces[g] : defaults).material;
        std::vector<std::uint32_t>& dst = by_slot[slot];
        dst.insert(dst.end(), by_group[g].begin(), by_group[g].end());
    }
    for (auto& [slot, idx] : by_slot) { out.materials.push_back(slot); out.submeshes.push_back(std::move(idx)); }
    compute_tangents(out);
    return true;
}

bool solid_of(const CsgBrush& b, const CsgFace& defaults, const Mat4d& to_world, BrushPictures pictures, const Bounds* whole, Solid& out, std::string& error) {
    if (b.shape == CsgBrushShape::Stairs) {
        // one box per step with the stairs' face groups (Solid::stairs' layout), united: a re-import of the stairs' float mesh can round slivers shut
        const double x = static_cast<double>(b.size.x), y = static_cast<double>(b.size.y), z = static_cast<double>(b.size.z);
        if (!(x > 0) || !(y > 0) || !(z > 0)) { error = "a brush size must be positive on every axis"; return false; }
        const int n = static_cast<int>(std::clamp<std::uint32_t>(b.steps, 1, 64));
        std::vector<Solid> parts;
        for (int i = 0; i < n; ++i) {
            const double z0 = -z / 2 + z * i / n, top = y * (i + 1) / n;
            CsgBrush step = b;
            step.shape = CsgBrushShape::Box;
            step.size = {f(x), f(top), f(z / 2 - z0)};
            const Mat4d at = Mat4d::translation({0, top / 2, (z0 + z / 2) / 2});
            Solid part;
            const Vec3d low{at.m[12], at.m[13], at.m[14]};  // the picture runs on from step to step
            const Bounds stairs{{-x / 2 - low.x, -low.y, -z / 2 - low.z}, {x / 2 - low.x, y - low.y, z / 2 - low.z}};
            if (!solid_of(step, defaults, to_world * at, pictures, &stairs, part, error)) return false;
            parts.push_back(part.transformed(at));
        }
        out = batch(parts, Op::Union);
        return out.valid(error);
    }
    JAGE_PROFILE_ZONE("csg.combine.brush", "csg");
    Solid prim;
    Mesh m;
    if (!primitive(b, prim, error) || !faces_of(prim, b, defaults, to_world, pictures, whole, m, error)) return false;
    return Solid::from_mesh(m, out, error);
}

}  // namespace

bool brush_mesh(const CsgBrush& b, const CsgFace& defaults, const Mat4d& to_world, Mesh& out, std::string& error, BrushPictures pictures) {
    JAGE_PROFILE_ZONE("csg.combine.brush", "csg");
    Solid s;
    if (b.shape == CsgBrushShape::Stairs) return solid_of(b, defaults, to_world, pictures, nullptr, s, error) && s.to_mesh(out, error);
    return primitive(b, s, error) && faces_of(s, b, defaults, to_world, pictures, nullptr, out, error);
}

bool brush_solid(const CsgBrush& b, const CsgFace& defaults, const Mat4d& to_world, Solid& out, std::string& error, BrushPictures pictures) {
    return solid_of(b, defaults, to_world, pictures, nullptr, out, error);
}

std::uint64_t CsgTree::hash() const {
    std::vector<std::uint8_t> bytes;
    put(bytes, settings.operation); put(bytes, settings.smoothing_angle); put(bytes, settings.collider);
    for (const schema::AssetRef<CsgMaterialTag>& m : settings.materials) put(bytes, m.id);
    put_face(bytes, settings.uv);
    put_node(bytes, root);
    if (settings.uv_layout != CsgUvLayout::Legacy) put(bytes, settings.uv_layout);  // a Legacy tree keeps the hash that snapshots hold
    return core::xxh64(bytes.data(), bytes.size());
}

bool read_brush(const scene::Document& doc, scene::LocalId id, CsgBrush& out) { return read_component(doc, id, schema::StructTraits<CsgBrush>::name, out); }
bool read_combine(const scene::Document& doc, scene::LocalId id, CsgCombine& out) { return read_component(doc, id, schema::StructTraits<CsgCombine>::name, out); }

scene::LocalId combine_of(const scene::Document& doc, scene::LocalId id) {
    for (const scene::Entity* e = doc.find(id); e != nullptr; e = e->parent.valid() ? doc.find(e->parent) : nullptr)
        if (e->components.contains(std::string(schema::StructTraits<CsgCombine>::name))) return e->id;
    return {};
}

core::json::Value to_json(const CsgBrush& b) { const schema::Type* t = schema::find_type(schema::StructTraits<CsgBrush>::name); return t == nullptr ? core::json::Value() : schema::to_json(*t, &b, codec()); }
core::json::Value to_json(const CsgCombine& c) { const schema::Type* t = schema::find_type(schema::StructTraits<CsgCombine>::name); return t == nullptr ? core::json::Value() : schema::to_json(*t, &c, codec()); }

bool tree_from_document(const scene::Document& doc, scene::LocalId combine, CsgTree& out, std::string& error) {
    out = CsgTree{};
    if (!read_combine(doc, combine, out.settings)) { error = "entity " + combine.str() + " has no CsgCombine"; return false; }
    if (!node_from_document(doc, combine, out.root, 0)) { error = "the combine " + combine.str() + " cannot be read"; return false; }
    return true;
}

bool tree_from_world(ecs::World& world, ecs::Entity combine, CsgTree& out, std::string& error) {
    out = CsgTree{};
    const CsgCombine* c = world.get_read<CsgCombine>(combine);
    if (c == nullptr) { error = "the entity has no CsgCombine"; return false; }
    out.settings = *c;
    if (!node_from_world(world, combine, out.root, 0, scene::Mat4::identity())) { error = "the combine is not alive"; return false; }
    return true;
}

Solid evaluate(const CsgTree& tree) {
    JAGE_PROFILE_ZONE("csg.combine.evaluate", "csg");
    const BrushPictures pictures{tree.settings.uv_layout, false};
    if (!tree.root.combine) {
        std::string error;
        Solid own;
        if (!brush_solid(tree.root.brush, tree.settings.uv, tree.root.world, own, error, pictures)) return Solid();
        return fold(own, true, tree.root.children, tree.settings.uv, pictures);
    }
    return fold(Solid(), false, tree.root.children, tree.settings.uv, pictures);
}

bool evaluate_combine(const scene::Document& doc, scene::LocalId combine, Solid& out, std::string& error) {
    CsgTree tree;
    if (!tree_from_document(doc, combine, tree, error)) return false;
    out = evaluate(tree);
    return out.valid(error);
}

bool combine_mesh(const CsgTree& tree, const Solid& result, Mesh& out, std::string& error) {
    JAGE_PROFILE_ZONE("csg.combine.mesh", "csg");
    return result.to_mesh(out, error, tree.settings.smoothing_angle);
}

ColliderShapes collider_from(const Solid& result, const Mesh& mesh, CsgCollider mode) {
    ColliderShapes c;
    c.mode = mode == CsgCollider::Convex ? CsgColliderMode::Convex : CsgColliderMode::Exact;
    // None is no empty Exact: each is a reason of its own for a body that has no shape
    if (mode == CsgCollider::None) { c.version = core::hash_combine(detail::content_of(c), 1); return c; }
    if (mode == CsgCollider::Convex) {
        std::string error;
        for (const Solid& part : result.decompose()) {
            Mesh hm;
            if (part.hull().to_mesh(hm, error)) c.hulls.push_back(hm.positions);
        }
    } else {
        c.vertices = mesh.positions;
        for (const std::vector<std::uint32_t>& s : mesh.submeshes) c.indices.insert(c.indices.end(), s.begin(), s.end());
    }
    c.version = detail::content_of(c);
    return c;
}

double snap(double value, double step) noexcept { return step > 0 ? std::round(value / step) * step : value; }
Vec3d snap(const Vec3d& p, double step) noexcept { return {snap(p.x, step), snap(p.y, step), snap(p.z, step)}; }

bool vertex_snap_offset(const std::vector<Vec3d>& vertices, const Vec3d& target, Vec3d& offset) noexcept {
    double best = -1;
    for (const Vec3d& v : vertices) {
        const Vec3d d = sub(target, v);
        const double dd = dot(d, d);
        if (best < 0 || dd < best) { best = dd; offset = d; }
    }
    return best >= 0;
}

std::vector<Vec3d> brush_world_vertices(const CsgBrush& b, const Mat4d& to_world) {
    std::vector<Vec3d> out;
    std::string error;
    Solid s;
    Mesh m;
    if (!primitive(b, s, error) || !s.to_mesh(m, error)) return out;
    for (const Vec3& p : m.positions) {
        const Vec3d w = to_world.point(d3(p));
        if (std::find_if(out.begin(), out.end(), [&](const Vec3d& q) { return q.x == w.x && q.y == w.y && q.z == w.z; }) == out.end()) out.push_back(w);
    }
    return out;
}

// ---- the runtime ------------------------------------------------------------------------------------------------------------
namespace {

struct CombineState {
    std::uint64_t built = 0, pending = 0;  // tree hashes
    Task task;
    std::shared_ptr<Mesh> job_mesh;
    CsgTree job_tree;
    Mesh mesh;
    std::shared_ptr<const ColliderShapes> collider;
    bool has_result = false;
    bool failed = false;  // the result's solid was not valid (reported when it came in)
    std::uint64_t stable = 0;  // the entity's StableId, 0 without one
    std::vector<std::uint64_t> materials;  // the slot materials of `mesh`
};
struct CombineTable { std::map<std::uint64_t, CombineState> combines; };

// never destroyed: a World that outlives the statics of this file still calls release_combines from its destructor
struct CombineTables {
    std::mutex mutex;
    std::unordered_map<const ecs::World*, std::unique_ptr<CombineTable>> map;
};
CombineTables& combine_tables() {
    static CombineTables* t = new CombineTables;
    return *t;
}

CombineTable& combine_table(ecs::World& w) {
    CombineTables& all = combine_tables();
    const std::lock_guard<std::mutex> lock(all.mutex);
    std::unique_ptr<CombineTable>& t = all.map[&w];
    if (!t) t = std::make_unique<CombineTable>();
    return *t;
}

bool nested(ecs::World& w, ecs::Entity e) {
    const ecs::Entity p = ecs::parent_of(w, e);
    return p.valid() && (w.has<CsgCombine>(p) || w.has<CsgBrush>(p));
}

void start_build(CombineState& st, const CsgTree& tree, std::uint64_t hash) {
    st.pending = hash;
    st.job_mesh = std::make_shared<Mesh>();
    st.job_tree = tree;
    st.task = submit([tree, out = st.job_mesh] {
        Solid s = evaluate(tree);
        std::string err;
        if (!combine_mesh(tree, s, *out, err)) *out = Mesh{};
        return s;
    }, "csg.combine");
}

void finish_build(ecs::World& world, ecs::Entity e, CombineState& st) {
    const Solid result = st.task.take();
    std::string err;
    st.failed = !result.valid(err);
    if (st.failed) core::emit(core::Severity::Error, "csg", "CsgCombine " + std::to_string(e.id()) + ": " + err);
    st.mesh = std::move(*st.job_mesh);
    st.job_mesh.reset();
    st.collider = std::make_shared<const ColliderShapes>(collider_from(result, st.mesh, st.job_tree.settings.collider));
    st.built = st.pending;
    st.has_result = true;
    st.materials.clear();
    for (const schema::AssetRef<CsgMaterialTag>& m : st.job_tree.settings.materials) st.materials.push_back(m.id);
    set_render_mesh(world, e, st.mesh, st.materials);
}

}  // namespace

bool has_unstarted_combines(ecs::World& world) {
    CombineTable& t = combine_table(world);
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<CsgCombine>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r) || nested(world, ents[r])) continue;
            if (!t.combines.contains(ents[r].id())) return true;
        }
    }
    return false;
}

bool update_combines(ecs::World& world, bool wait) {
    JAGE_PROFILE_ZONE("csg.combine.update", "csg");
    CombineTable& t = combine_table(world);
    std::vector<ecs::Entity> roots;
    {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<CsgCombine>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) roots.push_back(v.entities()[r]);
    }
    std::sort(roots.begin(), roots.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
    roots.erase(std::remove_if(roots.begin(), roots.end(), [&](ecs::Entity e) { return nested(world, e); }), roots.end());
    bool pending = false;
    for (const ecs::Entity e : roots) {
        CombineState& st = t.combines[e.id()];
        CsgTree tree;
        std::string error;
        if (!world.enabled(e) || !tree_from_world(world, e, tree, error)) { if (st.has_result) { clear_render_mesh(world, e); st = CombineState{}; } continue; }
        const ecs::StableId* stable = world.get_read<ecs::StableId>(e);
        st.stable = stable != nullptr ? stable->value : 0;
        const std::uint64_t h = tree.hash();
        // an earlier tree's job comes in first, then the changed tree starts its own
        for (bool more = true; more;) {
            more = false;
            if (!st.task.valid() && h != st.built) start_build(st, tree, h);
            if (st.task.valid() && (wait || jobs::worker_count() <= 1)) st.task.wait();
            if (!st.task.valid() || !st.task.done()) continue;
            finish_build(world, e, st);
            more = h != st.built;
        }
        pending = pending || st.task.valid();
    }
    for (auto it = t.combines.begin(); it != t.combines.end();) {
        if (std::binary_search(roots.begin(), roots.end(), ecs::Entity::from_id(it->first), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); })) { ++it; continue; }
        if (it->second.task.valid()) (void)it->second.task.take();
        if (it->second.has_result) clear_render_mesh(world, ecs::Entity::from_id(it->first));
        it = t.combines.erase(it);
    }
    return pending;
}

void adopt_combines(ecs::World& from, ecs::World& to) {
    CombineTable& source = combine_table(from);
    CombineTable& target = combine_table(to);
    std::unordered_map<std::uint64_t, ecs::Entity> made;
    bool indexed = false;
    for (auto it = source.combines.begin(); it != source.combines.end();) {
        const auto at = it++;
        const ecs::Entity was = ecs::Entity::from_id(at->first);
        const CombineState& st = at->second;
        if (st.stable == 0 || (!st.has_result && !st.task.valid()) || (&from == &to && from.alive(was))) continue;
        if (!indexed) {
            indexed = true;
            ecs::Query q(to, ecs::QueryDesc{{ecs::type_id<CsgCombine>(), ecs::type_id<ecs::StableId>()}, {}, {}, {}, false});
            for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) made.try_emplace(v.get_read<ecs::StableId>()[r].value, v.entities()[r]);
        }
        const auto now = made.find(st.stable);
        if (now == made.end() || target.combines.contains(now->second.id())) continue;
        if (st.has_result) { clear_render_mesh(from, was); set_render_mesh(to, now->second, st.mesh, st.materials); }
        auto node = source.combines.extract(at);
        node.key() = now->second.id();
        target.combines.insert(std::move(node));
    }
}

void release_combines(ecs::World& world) {
    CombineTables& all = combine_tables();
    std::unique_ptr<CombineTable> gone;
    {
        const std::lock_guard<std::mutex> lock(all.mutex);
        const auto it = all.map.find(&world);
        if (it == all.map.end()) return;
        gone = std::move(it->second);
        all.map.erase(it);
    }
    for (auto& [id, st] : gone->combines) if (st.task.valid()) (void)st.task.take();
}

const Mesh* combine_result(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity combine, std::uint64_t* hash) {
    CombineTable& t = combine_table(world);
    const auto it = t.combines.find(combine.id());
    if (it == t.combines.end() || !it->second.has_result) return nullptr;
    if (hash != nullptr) *hash = it->second.mesh.hash();
    return &it->second.mesh;
}

const ColliderShapes* combine_collider(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity combine) {
    CombineTable& t = combine_table(world);
    const auto it = t.combines.find(combine.id());
    return it == t.combines.end() || !it->second.has_result ? nullptr : it->second.collider.get();
}

namespace detail {

std::shared_ptr<const ColliderShapes> shared_combine_collider(ecs::World& world, ecs::Entity combine) {
    CombineTable& t = combine_table(world);
    const auto it = t.combines.find(combine.id());
    return it == t.combines.end() || !it->second.has_result ? nullptr : it->second.collider;
}

std::vector<CombineRecord> combine_records(ecs::World& world) {
    std::vector<CombineRecord> out;
    for (const auto& [id, st] : combine_table(world).combines) {
        const ecs::Entity e = ecs::Entity::from_id(id);
        if (!st.has_result || !world.alive(e) || !world.has<CsgCombine>(e)) continue;
        CsgTree tree;
        std::string error;
        const bool current = tree_from_world(world, e, tree, error) && tree.hash() == st.built;
        out.push_back(CombineRecord{id, st.built, st.failed, current ? nullptr : st.collider});
    }
    return out;
}

void restore_combines(ecs::World& world, const std::vector<CombineRecord>& records) {
    CombineTable& t = combine_table(world);
    const auto recorded = [&records](std::uint64_t id) { return std::binary_search(records.begin(), records.end(), CombineRecord{id, 0, false, nullptr}, [](const CombineRecord& a, const CombineRecord& b) { return a.entity < b.entity; }); };
    for (auto it = t.combines.begin(); it != t.combines.end();) {
        CombineState& st = it->second;
        if (st.task.valid()) (void)st.task.take();
        st.job_mesh.reset();
        if (recorded(it->first)) { ++it; continue; }
        if (st.has_result) clear_render_mesh(world, ecs::Entity::from_id(it->first));
        it = t.combines.erase(it);
    }
    std::vector<ecs::Entity> building;
    for (const CombineRecord& r : records) {
        const ecs::Entity e = ecs::Entity::from_id(r.entity);
        if (!world.alive(e) || !world.has<CsgCombine>(e)) continue;
        CombineState& st = t.combines[r.entity];
        if (st.has_result && st.built == r.built) continue;
        if (st.has_result) clear_render_mesh(world, e);
        st = CombineState{};
        CsgTree tree;
        std::string error;
        if (r.carried != nullptr) {
            // its brushes changed since: this collider holds until the next update builds the changed tree
            st.collider = r.carried;
            st.built = r.built;
            st.failed = r.failed;
            st.has_result = true;
        } else if (tree_from_world(world, e, tree, error) && tree.hash() == r.built) {
            start_build(st, tree, r.built);
            building.push_back(e);
        }
    }
    for (const ecs::Entity e : building) finish_build(world, e, t.combines.find(e.id())->second);
}

}  // namespace detail

CombineStatus combine_status(ecs::World& world, ecs::Entity combine) {
    if (!world.alive(combine) || !world.has<CsgCombine>(combine)) return CombineStatus::NotACombine;
    if (nested(world, combine)) return CombineStatus::Nested;
    CombineTable& t = combine_table(world);
    const auto it = t.combines.find(combine.id());
    if (it == t.combines.end() || !it->second.has_result) return CombineStatus::Pending;
    return it->second.failed ? CombineStatus::Failed : CombineStatus::Ready;
}

}  // namespace jage::csg

JAGE_SYSTEM("csg.combines", "csg") {
    s.group(jage::schema::SystemGroup::LateSimulation).reads<CsgCombine>().reads<CsgBrush>().doc("rebuilds every greybox combine whose brushes changed as a job and hands its mesh and collider on (manual 34, \"Greybox brushes\")");
}

namespace jage::csg {
namespace {
std::shared_ptr<void> attach_combines(sim::Simulation& simulation) {
    sim::System s = sim::declared("csg.combines");
    s.main = [](ecs::World& w, const sim::Tick&, void*) { update_combines(w, scripting::fixed_clock()); };
    std::string error;
    if (simulation.add(std::move(s), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "csg", "csg.combines: " + error); return nullptr; }
    return std::shared_ptr<void>(new int(0), [w = &simulation.world()](int* p) { release_combines(*w); delete p; });
}
}  // namespace
}  // namespace jage::csg

static const jage::schema::Registration jage_csg_brush_registration{[] { jage::sim::register_world_systems(&jage::csg::attach_combines); }};
// a world destroyed without a Simulation to end its combines takes them along
static const jage::schema::Registration jage_csg_combine_world_hook{[] { jage::ecs::on_world_destroy(&jage::csg::release_combines); }};

namespace jage::csg {
namespace {
// csg/greybox: a combine of a box, a subtracted cylinder and a wedge has its volume and rebuilds to the same bytes
bool probe_greybox() {
    scene::link_builtin_components();
    scene::Document doc;
    const auto transform = [](double x, double y, double z) { return core::json::Value(core::json::Object{{"position", core::json::Value(core::json::Array{core::json::Value(x), core::json::Value(y), core::json::Value(z)})}}); };
    const auto brush = [](CsgBrushShape shape, CsgBrushOp op, schema::Vec3 size) { CsgBrush b; b.shape = shape; b.operation = op; b.size = size; return to_json(b); };
    scene::Entity& root = doc.create("Greybox", {});
    root.components["Transform"] = transform(0, 0, 0);
    root.components["CsgCombine"] = to_json(CsgCombine{});
    const scene::LocalId combine = root.id;
    const std::pair<core::json::Value, core::json::Value> parts[] = {{brush(CsgBrushShape::Box, CsgBrushOp::Add, {4, 2, 4}), transform(0, 0, 0)}, {brush(CsgBrushShape::Cylinder, CsgBrushOp::Subtract, {1, 3, 1}), transform(0, 0, 0)}, {brush(CsgBrushShape::Wedge, CsgBrushOp::Add, {2, 1, 2}), transform(4, -1, 0)}};
    for (const auto& [b, t] : parts) { scene::Entity& e = doc.create("Brush", combine); e.components["CsgBrush"] = b; e.components["Transform"] = t; }
    Solid s;
    std::string error;
    if (!evaluate_combine(doc, combine, s, error)) { core::emit(core::Severity::Error, "csg", "greybox: " + error); return false; }
    const double expected = 32 - 2 * Solid::cylinder(1, 0.5, 16).volume() + 2;
    if (std::fabs(s.volume() - expected) > 1e-6) { core::emit(core::Severity::Error, "csg", "greybox: the combine has the wrong volume"); return false; }
    CsgTree tree;
    Mesh a, b;
    if (!tree_from_document(doc, combine, tree, error) || !combine_mesh(tree, evaluate(tree), a, error) || !combine_mesh(tree, evaluate(tree), b, error) || a.hash() != b.hash()) { core::emit(core::Severity::Error, "csg", "greybox: the rebuild is not deterministic"); return false; }
    return true;
}
}  // namespace
}  // namespace jage::csg

JAGE_TEST_SCENE_PROBE("greybox", "csg", &jage::csg::probe_greybox);
