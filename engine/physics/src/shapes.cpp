// Jolt shapes from Collider components: primitives, convex hulls, meshes, heightfields, CSG colliders, compounds (manual 35).
#include "jolt.hpp"
#include "mesh_reads.hpp"
#include "jage/core/diagnostics.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <set>

#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/scene/asset_users.hpp"

namespace jage::physics::detail {
namespace {

struct BoundMesh { Geometry geometry; bool caller = false, refreshing = false; };
std::mutex g_meshes_mutex;
std::map<std::uint64_t, BoundMesh> g_meshes;
std::map<std::uint64_t, std::size_t> g_mesh_reads;
std::set<std::uint64_t> g_failed_meshes;
std::map<std::uint64_t, std::uint32_t> g_held_meshes;  // by id: the MeshHolds that name it
std::mutex g_binder_mutex;  // one rebinding at a time; held without g_meshes_mutex
std::function<bool(std::uint64_t)> g_binder;
std::set<std::uint64_t> g_unbindable;  // misses the binder could not bind, asked once
std::atomic<std::uint64_t> g_mesh_changes{0};
void mesh_changed() noexcept { g_mesh_changes.fetch_add(1, std::memory_order_release); }

JPH::RefConst<JPH::Shape> make(JPH::ShapeSettings& s, std::string& error) {
    JPH::ShapeSettings::ShapeResult r = s.Create();
    if (r.HasError()) { error = std::string(r.GetError().c_str()); return nullptr; }
    return r.Get();
}

struct Hasher {
    std::uint64_t h = 0;
    template <typename T> void add(const T& v) { h = core::xxh64(&v, sizeof v, h); }
    template <typename T> void add(std::span<const T> v) { if (!v.empty()) h = core::xxh64(v.data(), v.size_bytes(), h); }
    void vec(Vec3 v) { add(v.x); add(v.y); add(v.z); }
    void vec(JPH::Vec3Arg v) { add(v.GetX()); add(v.GetY()); add(v.GetZ()); }
    void quat(Quat q) { add(q.x); add(q.y); add(q.z); add(q.w); }
};

// Never 0; a bound mesh and shape data of the same points and triangles have one id.
std::uint64_t content_of(std::span<const Vec3> points, std::span<const std::uint32_t> indices, std::span<const float> heights = {}, std::uint32_t samples = 0, float spacing = 1) {
    Hasher h;
    const std::uint64_t counts[5] = {points.size(), indices.size(), heights.size(), samples, std::bit_cast<std::uint32_t>(spacing)};
    h.add(counts);
    h.add(points);
    h.add(indices);
    h.add(heights);
    return h.h != 0 ? h.h : 1;
}

void hash_collider(Hasher& h, const Collider& c, const MaterialValues& m) {
    h.add(static_cast<std::uint8_t>(c.shape)); h.vec(c.size); h.vec(c.center); h.quat(c.rotation); h.add(c.mesh.id); h.add(c.density);
    h.add(c.material.id); h.add(m.friction); h.add(m.restitution); h.add(c.layer); h.add(c.collides_with); h.add(static_cast<std::uint8_t>(c.trigger));
}

// A Csg collider's result and why it builds no shape: a result still being built waits without a word, a failed combine was reported by the CSG itself.
void read_csg(ecs::World& world, ShapeInput& in) {
    const bool body = world.has<csg::CsgBody>(in.collider);
    const csg::CombineStatus status = body ? csg::CombineStatus::NotACombine : csg::combine_status(world, in.collider);
    if (!body && status == csg::CombineStatus::NotACombine) { in.missing = "a Csg collider's entity has neither a CsgCombine nor a CsgBody"; return; }
    if (body && csg::awaits_mesh(world, in.collider)) { in.importing = true; in.missing = ""; return; }
    if (std::shared_ptr<const csg::ColliderShapes> c = csg::shared_collider(world, in.collider)) in.geometry = geometry_of(std::move(c));
    if (status == csg::CombineStatus::Nested) { in.missing = "a Csg collider on a nested CsgCombine: the root combine holds the result"; return; }
    if (in.geometry.csg == nullptr || status == csg::CombineStatus::Failed) { in.missing = ""; return; }
    if (!body && world.get_read<csg::CsgCombine>(in.collider)->collider == csg::CsgCollider::None) { in.missing = "a Csg collider on a CsgCombine whose collider is None"; return; }
    const csg::ColliderShapes& c = *in.geometry.csg;
    if (c.mode == csg::CsgColliderMode::Exact ? c.vertices.empty() : c.hulls.empty()) in.missing = body && csg::named_unbound_mesh(world, in.collider) ? "" : "a Csg collider is empty: the CSG result has no volume";
}

// One collider's shape in its own frame, the scale baked in (sphere, capsule and cylinder take the largest of their axes).
JPH::RefConst<JPH::Shape> leaf(const ShapeInput& in, JPH::Vec3 scale, MotionType motion, std::string& error) {
    const bool dynamic = motion == MotionType::Dynamic;
    const bool sharp = motion == MotionType::Static;
    const Collider& c = in.c;
    const std::uint64_t user = in.collider.id();
    JPH::RefConst<JPH::Shape> shape;
    switch (c.shape) {
        case ShapeKind::Box:
        case ShapeKind::Sphere:
        case ShapeKind::Capsule:
        case ShapeKind::Cylinder: shape = primitive_shape(c, scale, error, sharp); break;
        case ShapeKind::Convex:
            if (in.missing != nullptr) { error = in.missing; return nullptr; }
            return hull_shape(in.geometry.data->points, to_jolt(c.size) * scale, c.density, user, error, sharp);
        case ShapeKind::Mesh: {
            if (in.missing != nullptr) { error = in.missing; return nullptr; }
            const ShapeData& d = *in.geometry.data;
            // Jolt has no mass for a triangle mesh: a dynamic body takes the mesh's convex hull
            if (dynamic) return hull_shape(d.points, to_jolt(c.size) * scale, c.density, user, error);
            return mesh_shape(d.points, d.indices, to_jolt(c.size) * scale, user, error);
        }
        case ShapeKind::Heightfield: {
            if (dynamic) { error = "a Heightfield collider cannot be dynamic"; return nullptr; }
            if (in.missing != nullptr) { error = in.missing; return nullptr; }
            const ShapeData& hd = *in.geometry.data;
            const float extent = static_cast<float>(hd.samples - 1) * hd.spacing;
            const JPH::Vec3 s3 = JPH::Vec3(hd.spacing, 1, hd.spacing) * scale;
            JPH::HeightFieldShapeSettings s(hd.heights.data(), JPH::Vec3(-extent * 0.5f, 0, -extent * 0.5f) * scale, s3, hd.samples);
            shape = make(s, error);
            break;
        }
        case ShapeKind::Csg: {
            if (in.missing != nullptr) { error = in.missing; return nullptr; }
            const csg::ColliderShapes* cs = in.geometry.csg.get();
            if (cs->mode == csg::CsgColliderMode::Exact && !dynamic && !cs->indices.empty()) {
                std::vector<Vec3> points(cs->vertices.size());
                for (std::size_t i = 0; i < points.size(); ++i) points[i] = {cs->vertices[i].x, cs->vertices[i].y, cs->vertices[i].z};
                return mesh_shape(points, cs->indices, scale, user, error);
            }
            std::vector<std::vector<Vec3>> hulls;
            if (cs->mode == csg::CsgColliderMode::Exact) {
                std::vector<Vec3> all;
                for (const csg::Vec3& v : cs->vertices) all.push_back({v.x, v.y, v.z});
                hulls.push_back(std::move(all));
            } else {
                for (const std::vector<csg::Vec3>& h : cs->hulls) {
                    std::vector<Vec3> pts;
                    for (const csg::Vec3& v : h) pts.push_back({v.x, v.y, v.z});
                    hulls.push_back(std::move(pts));
                }
            }
            if (hulls.empty()) { error = "a Csg collider is empty"; return nullptr; }
            if (hulls.size() == 1) return hull_shape(hulls.front(), scale, c.density, user, error, sharp);
            JPH::StaticCompoundShapeSettings compound;
            for (const std::vector<Vec3>& h : hulls) {
                JPH::RefConst<JPH::Shape> part = hull_shape(h, scale, c.density, user, error, sharp);
                if (part == nullptr) return nullptr;
                compound.AddShape(JPH::Vec3::sZero(), JPH::Quat::sIdentity(), part.GetPtr());
            }
            return make(compound, error);
        }
    }
    if (shape != nullptr) const_cast<JPH::Shape*>(shape.GetPtr())->SetUserData(user);
    return shape;
}

}  // namespace

void decompose_rt(const JPH::Mat44& m, JPH::Vec3& position, JPH::Quat& rotation, JPH::Vec3& scale) {
    position = m.GetTranslation();
    float sx = m.GetAxisX().Length(), sy = m.GetAxisY().Length(), sz = m.GetAxisZ().Length();
    if (m.GetAxisX().Cross(m.GetAxisY()).Dot(m.GetAxisZ()) < 0) sx = -sx;
    scale = JPH::Vec3(sx, sy, sz);
    if (sx == 0 || sy == 0 || sz == 0) { rotation = JPH::Quat::sIdentity(); return; }
    const JPH::Mat44 r(JPH::Vec4(m.GetAxisX() / sx, 0), JPH::Vec4(m.GetAxisY() / sy, 0), JPH::Vec4(m.GetAxisZ() / sz, 0), JPH::Vec4(0, 0, 0, 1));
    rotation = r.GetQuaternion().Normalized();
}

float linear_det(const JPH::Mat44& m) noexcept { return m.GetAxisX().Cross(m.GetAxisY()).Dot(m.GetAxisZ()); }

float linear_shear(const JPH::Mat44& m) noexcept {
    const JPH::Vec3 c0 = m.GetAxisX(), c1 = m.GetAxisY(), c2 = m.GetAxisZ();
    const float l0 = c0.Length(), l1 = c1.Length(), l2 = c2.Length();
    if (!(l0 > 0.0f && l1 > 0.0f && l2 > 0.0f)) return 0.0f;
    const JPH::Vec3 u0 = c0 / l0, u1 = c1 / l1, u2 = c2 / l2;
    return std::max({std::fabs(u0.Dot(u1)), std::fabs(u0.Dot(u2)), std::fabs(u1.Dot(u2))});
}

namespace {
float canon_zero(float v) noexcept { return v == 0.0f ? 0.0f : v; }

bool load_cached_mesh(std::uint64_t mesh_id, AffineGeometryCache* cache, std::vector<Vec3>& tmp_pts, std::vector<std::uint32_t>& tmp_idx,
                      std::span<const Vec3>& pts, std::span<const std::uint32_t>& idx, std::string& error) {
    if (cache != nullptr) {
        auto it = cache->meshes.find(mesh_id);
        if (it == cache->meshes.end()) {
            std::pair<std::vector<Vec3>, std::vector<std::uint32_t>> g;
            if (mesh_id == 0) { error = "it names no mesh"; return false; }
            if (!bound_geometry(mesh_id, g.first, g.second)) { error = "its mesh asset is not bound (physics::bind_mesh)"; return false; }
            it = cache->meshes.emplace(mesh_id, std::move(g)).first;
        }
        pts = it->second.first;
        idx = it->second.second;
        return true;
    }
    if (mesh_id == 0) { error = "it names no mesh"; return false; }
    if (!bound_geometry(mesh_id, tmp_pts, tmp_idx)) { error = "its mesh asset is not bound (physics::bind_mesh)"; return false; }
    pts = tmp_pts;
    idx = tmp_idx;
    return true;
}
}  // namespace

JPH::RefConst<JPH::Shape> build_static_leaf(ShapeKind shape, Vec3 size, std::uint64_t mesh, float density, std::uint64_t user, const JPH::Mat44& m, AffineGeometryCache* cache,
                                            std::string_view owner_name, JPH::Vec3& out_position, JPH::Quat& out_rotation, std::string& error,
                                            std::span<const Vec3> override_pts, std::span<const std::uint32_t> override_idx) {
    const float shear = linear_shear(m);
    const bool sheared = shear > 1e-5f;
    const bool curved = shape == ShapeKind::Sphere || shape == ShapeKind::Capsule || shape == ShapeKind::Cylinder;
    const bool use_cache = cache != nullptr && (shape == ShapeKind::Box || mesh != 0);
    if (sheared && curved) {
        core::emit(core::Severity::Warning, "physics", std::string(owner_name) + ": sheared curved collider keeps its decomposed primitive shape");
    }
    if (!sheared || curved) {
        JPH::Vec3 scale;
        decompose_rt(m, out_position, out_rotation, scale);
        if (shape == ShapeKind::Box || curved) {
            Collider c;
            c.shape = shape;
            c.size = size;
            c.density = density;
            JPH::RefConst<JPH::Shape> s = primitive_shape(c, scale, error, true);
            if (s != nullptr && user != 0) const_cast<JPH::Shape*>(s.GetPtr())->SetUserData(user);
            return s;
        }
        if (shape != ShapeKind::Convex && shape != ShapeKind::Mesh) { error = "a static record is Box, Sphere, Capsule, Cylinder, Convex or Mesh"; return nullptr; }
        const JPH::Vec3 s = to_jolt(size) * scale;
        AffineGeometryCache::Key key;
        if (use_cache) {
            key.mesh = mesh;
            key.hull = shape == ShapeKind::Convex;
            key.scale[0] = canon_zero(s.GetX()); key.scale[1] = canon_zero(s.GetY()); key.scale[2] = canon_zero(s.GetZ());
            if (const auto it = cache->shapes.find(key); it != cache->shapes.end()) return it->second;
        }
        std::vector<Vec3> tmp_pts;
        std::vector<std::uint32_t> tmp_idx;
        std::span<const Vec3> pts = override_pts;
        std::span<const std::uint32_t> idx = override_idx;
        if (pts.empty() && !load_cached_mesh(mesh, cache, tmp_pts, tmp_idx, pts, idx, error)) return nullptr;
        JPH::RefConst<JPH::Shape> built = shape == ShapeKind::Convex ? hull_shape(pts, s, density, user, error, true) : mesh_shape(pts, idx, s, user, error);
        if (built != nullptr && use_cache) cache->shapes.emplace(key, built);
        return built;
    }
    if (shape != ShapeKind::Box && shape != ShapeKind::Convex && shape != ShapeKind::Mesh) {
        error = "a static record is Box, Sphere, Capsule, Cylinder, Convex or Mesh";
        return nullptr;
    }
    out_position = m.GetTranslation();
    out_rotation = JPH::Quat::sIdentity();
    AffineGeometryCache::ShearedKey skey;
    if (use_cache) {
        skey.shape = shape;
        skey.mesh = shape == ShapeKind::Box ? 0u : mesh;
        skey.size[0] = canon_zero(size.x); skey.size[1] = canon_zero(size.y); skey.size[2] = canon_zero(size.z);
        const JPH::Vec3 c0 = m.GetAxisX(), c1 = m.GetAxisY(), c2 = m.GetAxisZ();
        skey.linear[0] = canon_zero(c0.GetX()); skey.linear[1] = canon_zero(c0.GetY()); skey.linear[2] = canon_zero(c0.GetZ());
        skey.linear[3] = canon_zero(c1.GetX()); skey.linear[4] = canon_zero(c1.GetY()); skey.linear[5] = canon_zero(c1.GetZ());
        skey.linear[6] = canon_zero(c2.GetX()); skey.linear[7] = canon_zero(c2.GetY()); skey.linear[8] = canon_zero(c2.GetZ());
        if (const auto it = cache->sheared.find(skey); it != cache->sheared.end()) return it->second;
    }
    JPH::RefConst<JPH::Shape> built;
    if (shape == ShapeKind::Box) {
        if (std::fabs(linear_det(m)) <= 1e-9f) { error = "sheared box has a singular linear transform"; return nullptr; }
        const float hx = std::fabs(size.x) * 0.5f, hy = std::fabs(size.y) * 0.5f, hz = std::fabs(size.z) * 0.5f;
        JPH::Array<JPH::Vec3> corners;
        corners.reserve(8);
        for (int sx : {-1, 1})
            for (int sy : {-1, 1})
                for (int sz : {-1, 1})
                    corners.push_back(m.Multiply3x3(JPH::Vec3(static_cast<float>(sx) * hx, static_cast<float>(sy) * hy, static_cast<float>(sz) * hz)));
        JPH::ConvexHullShapeSettings s(corners, 0.0f);
        s.SetDensity(density);
        built = make(s, error);
    } else {
        std::vector<Vec3> tmp_pts;
        std::vector<std::uint32_t> tmp_idx;
        std::span<const Vec3> pts = override_pts;
        std::span<const std::uint32_t> idx = override_idx;
        if (pts.empty() && !load_cached_mesh(mesh, cache, tmp_pts, tmp_idx, pts, idx, error)) return nullptr;
        const JPH::Vec3 sz = to_jolt(size);
        if (shape == ShapeKind::Convex) {
            JPH::Array<JPH::Vec3> p;
            p.reserve(pts.size());
            for (const Vec3& v : pts) p.push_back(m.Multiply3x3(to_jolt(v) * sz));
            if (p.size() < 4) { error = "a convex hull needs at least 4 points"; return nullptr; }
            JPH::ConvexHullShapeSettings s(p, 0.0f);
            s.SetDensity(density);
            built = make(s, error);
        } else {
            if (idx.size() < 3 || idx.size() % 3 != 0) { error = "a mesh collider needs whole triangles"; return nullptr; }
            JPH::VertexList v;
            v.reserve(pts.size());
            for (const Vec3& pt : pts) {
                const JPH::Vec3 t = m.Multiply3x3(to_jolt(pt) * sz);
                v.push_back(JPH::Float3(t.GetX(), t.GetY(), t.GetZ()));
            }
            const bool flip = linear_det(m) < 0.0f;
            JPH::IndexedTriangleList tris;
            tris.reserve(idx.size() / 3);
            for (std::size_t i = 0; i + 2 < idx.size(); i += 3) {
                if (idx[i] >= pts.size() || idx[i + 1] >= pts.size() || idx[i + 2] >= pts.size()) { error = "a mesh collider's index is out of range"; return nullptr; }
                tris.push_back(flip ? JPH::IndexedTriangle(idx[i], idx[i + 2], idx[i + 1]) : JPH::IndexedTriangle(idx[i], idx[i + 1], idx[i + 2]));
            }
            JPH::MeshShapeSettings s(std::move(v), std::move(tris));
            built = make(s, error);
        }
    }
    if (built != nullptr && user != 0) const_cast<JPH::Shape*>(built.GetPtr())->SetUserData(user);
    if (built != nullptr && use_cache) cache->sheared.emplace(skey, built);
    return built;
}

JPH::RefConst<JPH::Shape> hull_shape(std::span<const Vec3> points, JPH::Vec3 scale, float density, std::uint64_t user, std::string& error, bool sharp) {
    JPH::Array<JPH::Vec3> p;
    p.reserve(points.size());
    for (const Vec3& v : points) p.push_back(to_jolt(v) * scale);
    if (p.size() < 4) { error = "a convex hull needs at least 4 points"; return nullptr; }
    JPH::ConvexHullShapeSettings s(p, sharp ? 0.0f : JPH::cDefaultConvexRadius);
    s.SetDensity(density);
    JPH::RefConst<JPH::Shape> shape = make(s, error);
    if (shape != nullptr) const_cast<JPH::Shape*>(shape.GetPtr())->SetUserData(user);
    return shape;
}

JPH::RefConst<JPH::Shape> mesh_shape(std::span<const Vec3> points, std::span<const std::uint32_t> indices, JPH::Vec3 scale, std::uint64_t user, std::string& error) {
    if (indices.empty()) { error = "its mesh has no triangles"; return nullptr; }
    if (indices.size() % 3 != 0) { error = "a mesh collider needs whole triangles"; return nullptr; }
    JPH::VertexList v;
    v.reserve(points.size());
    for (const Vec3& p : points) { const JPH::Vec3 s = to_jolt(p) * scale; v.push_back(JPH::Float3(s.GetX(), s.GetY(), s.GetZ())); }
    const bool flip = scale.GetX() * scale.GetY() * scale.GetZ() < 0;
    JPH::IndexedTriangleList tris;
    tris.reserve(indices.size() / 3);
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        if (indices[i] >= points.size() || indices[i + 1] >= points.size() || indices[i + 2] >= points.size()) { error = "a mesh collider's index is out of range"; return nullptr; }
        tris.push_back(flip ? JPH::IndexedTriangle(indices[i], indices[i + 2], indices[i + 1]) : JPH::IndexedTriangle(indices[i], indices[i + 1], indices[i + 2]));
    }
    JPH::MeshShapeSettings s(std::move(v), std::move(tris));
    // Jolt has dropped the triangles without an area
    if (s.mIndexedTriangles.empty()) { error = "its mesh has no usable triangles, all have no area"; return nullptr; }
    JPH::RefConst<JPH::Shape> shape = make(s, error);
    if (shape != nullptr) const_cast<JPH::Shape*>(shape.GetPtr())->SetUserData(user);
    return shape;
}

JPH::RefConst<JPH::Shape> primitive_shape(const Collider& c, JPH::Vec3 scale, std::string& error, bool sharp) {
    const JPH::Vec3 a = scale.Abs();
    switch (c.shape) {
        case ShapeKind::Box: {
            const JPH::Vec3 half = JPH::Vec3::sMax(to_jolt(c.size).Abs() * a * 0.5f, JPH::Vec3::sReplicate(1e-3f));
            JPH::BoxShapeSettings s(half, sharp ? 0.0f : std::min(JPH::cDefaultConvexRadius, half.ReduceMin() * 0.5f));
            s.SetDensity(c.density);
            return make(s, error);
        }
        case ShapeKind::Sphere: {
            JPH::SphereShapeSettings s(std::max(1e-3f, std::fabs(c.size.x) * 0.5f * a.ReduceMax()));
            s.SetDensity(c.density);
            return make(s, error);
        }
        case ShapeKind::Capsule: {
            const float r = std::max(1e-3f, std::fabs(c.size.x) * 0.5f * std::max(a.GetX(), a.GetZ()));
            const float half = std::fabs(c.size.y) * 0.5f * a.GetY() - r;
            if (half <= 1e-4f) { JPH::SphereShapeSettings s(r); s.SetDensity(c.density); return make(s, error); }
            JPH::CapsuleShapeSettings s(half, r);
            s.SetDensity(c.density);
            return make(s, error);
        }
        case ShapeKind::Cylinder: {
            const float r = std::max(1e-3f, std::fabs(c.size.x) * 0.5f * std::max(a.GetX(), a.GetZ()));
            const float half = std::max(1e-3f, std::fabs(c.size.y) * 0.5f * a.GetY());
            JPH::CylinderShapeSettings s(half, r, std::min(JPH::cDefaultConvexRadius, std::min(half, r) * 0.5f));
            s.SetDensity(c.density);
            return make(s, error);
        }
        default: break;
    }
    error = "not a primitive shape";
    return nullptr;
}

void world_triangles(const JPH::Shape& shape, JPH::RVec3 position_com, JPH::Quat rotation, const OriginFrame& frame, std::vector<Vec3>& out) {
    // compound and decorated shapes have no triangles of their own: their leaves, each placed, have
    thread_local JPH::AllHitCollisionCollector<JPH::TransformedShapeCollector> leaves;
    leaves.Reset();
    shape.CollectTransformedShapes(JPH::AABox::sBiggest(), JPH::Vec3::sZero(), rotation, JPH::Vec3::sOne(), JPH::SubShapeIDCreator(), leaves, {});
    JPH::Float3 tri[JPH::Shape::cGetTrianglesMinTrianglesRequested * 3];
    for (const JPH::TransformedShape& leaf : leaves.mHits) {
        JPH::Shape::GetTrianglesContext ctx;
        leaf.GetTrianglesStart(ctx, JPH::AABox::sBiggest(), JPH::RVec3::sZero());
        for (;;) {
            const int n = leaf.GetTrianglesNext(ctx, JPH::Shape::cGetTrianglesMinTrianglesRequested, tri);
            if (n == 0) break;
            for (int i = 0; i < n * 3; ++i)
                out.push_back(frame.pos_to_local(position_com + JPH::RVec3(static_cast<double>(tri[i].x), static_cast<double>(tri[i].y), static_cast<double>(tri[i].z))));
        }
    }
}

void MeshRead::pending() {
    const std::lock_guard lock(g_meshes_mutex);
    started = true;
    ++g_mesh_reads[asset];
    if (auto old = g_meshes.find(asset); old != g_meshes.end()) old->second.refreshing = true;
    g_failed_meshes.erase(asset);
    mesh_changed();
    ++mesh_waits;
}

MeshRead::~MeshRead() {
    if (!started) return;
    const std::lock_guard lock(g_meshes_mutex);
    const auto at = g_mesh_reads.find(asset);
    if (--at->second == 0) {
        g_mesh_reads.erase(at);
        if (auto old = g_meshes.find(asset); old != g_meshes.end()) old->second.refreshing = false;
        else if (failed) g_failed_meshes.insert(asset);
        mesh_changed();
    }
    --mesh_waits;
}

std::uint64_t mesh_changes() noexcept { return g_mesh_changes.load(std::memory_order_acquire); }

bool reading_mesh(std::uint64_t asset) {
    const std::lock_guard lock(g_meshes_mutex);
    if (!g_mesh_reads.contains(asset)) return false;
    const auto m = g_meshes.find(asset);
    return m == g_meshes.end() || m->second.refreshing;
}

bool bound_geometry(std::uint64_t asset_id, std::vector<Vec3>& points, std::vector<std::uint32_t>& indices) {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    const auto m = g_meshes.find(asset_id);
    if (m == g_meshes.end()) return false;
    points = m->second.geometry.data->points;
    indices = m->second.geometry.data->indices;
    return true;
}

Geometry geometry_of(ShapeData data) {
    Geometry g;
    g.id = content_of(data.points, data.indices, data.heights, data.samples, data.spacing);
    g.data = std::make_shared<const ShapeData>(std::move(data));
    return g;
}

Geometry geometry_of(std::shared_ptr<const csg::ColliderShapes> collider) {
    Geometry g;
    g.id = collider->version;
    g.csg = std::move(collider);
    return g;
}

bool fits(ShapeKind shape, const Geometry& g) {
    if (shape == ShapeKind::Csg) return g.csg != nullptr;
    if (shape == ShapeKind::Convex || shape == ShapeKind::Mesh) return g.data != nullptr;
    if (shape == ShapeKind::Heightfield) return g.data != nullptr && g.data->samples >= 4 && g.data->heights.size() == std::size_t{g.data->samples} * g.data->samples;
    return g.id == 0;
}

void read_source(ecs::World& world, const Table& t, ShapeInput& in, bool ask) {
    in.geometry = {};
    in.missing = nullptr;
    in.importing = false;
    const ShapeKind shape = in.c.shape;
    if (shape == ShapeKind::Csg) {
        read_csg(world, in);
        if (t.quiet_csg && in.missing != nullptr) in.missing = "";
        return;
    }
    if (shape != ShapeKind::Convex && shape != ShapeKind::Mesh && shape != ShapeKind::Heightfield) return;
    // data set from code wins over the mesh asset
    const auto d = t.data.find(in.collider.id());
    if (shape == ShapeKind::Heightfield) {
        if (d != t.data.end()) in.geometry = d->second;
        if (!fits(shape, in.geometry)) in.missing = "a Heightfield collider needs samples x samples heights (set_shape_data, at least 4 x 4)";
        return;
    }
    if (d != t.data.end() && !d->second.data->points.empty()) { in.geometry = d->second; return; }
    const std::uint64_t mesh = in.c.mesh.id;
    if (mesh == 0) {
        in.missing = shape == ShapeKind::Convex ? "a Convex collider has no points: set_shape_data or a mesh asset" : "a Mesh collider has no triangles: set_shape_data or a mesh asset";
        return;
    }
    const auto take = [&] {
        const std::lock_guard<std::mutex> lock(g_meshes_mutex);
        const auto m = g_meshes.find(mesh);
        if (m != g_meshes.end() && !m->second.refreshing) { in.geometry = m->second.geometry; return true; }
        if (g_mesh_reads.contains(mesh)) {
            in.importing = true;
            in.missing = "";
            return true;
        }
        if (!g_failed_meshes.contains(mesh)) return false;
        in.missing = "";  // the reader already reported it
        return true;
    };
    if (take()) return;
    if (ask) {
        // a mesh a release freed while a collider still names it binds again
        const std::lock_guard<std::mutex> lock(g_binder_mutex);
        if (take()) return;
        if (g_binder && !g_unbindable.contains(mesh)) {
            const bool bound = g_binder(mesh);
            if (take()) return;
            if (!bound) g_unbindable.insert(mesh);
        }
    }
    in.missing = "the mesh asset of a collider is not bound (physics::bind_mesh)";
}

std::uint64_t identity(const ShapeRecipe& r) {
    Hasher h;
    if (r.plane_2d) h.add(kPlane2D | (r.one_way ? kOneWay : 0u));
    h.add(static_cast<std::uint8_t>(r.motion)); h.add(r.mass); h.vec(r.center_of_mass); h.add(static_cast<std::uint8_t>(r.quality));
    h.vec(r.scale); h.add(r.extra_mass);
    h.add(static_cast<std::uint8_t>(r.static_sheared ? 1 : 0));
    h.add(static_cast<std::uint8_t>(r.affine_chain ? 1 : 0));
    if (r.static_sheared || r.affine_chain)
        for (JPH::uint c = 0; c < 3; ++c) { const JPH::Vec4 col = r.linear.GetColumn4(c); h.add(col.GetX()); h.add(col.GetY()); h.add(col.GetZ()); }
    for (const ShapeInput& in : r.inputs) {
        h.add(in.collider.id());
        hash_collider(h, in.c, in.material);
        for (JPH::uint c = 0; c < 4; ++c) { const JPH::Vec4 col = in.local.GetColumn4(c); h.add(col.GetX()); h.add(col.GetY()); h.add(col.GetZ()); h.add(col.GetW()); }
        h.add(in.geometry.id);
    }
    return h.h;
}

namespace {

JPH::RefConst<JPH::Shape> body_shape(const ShapeRecipe& recipe, std::string& error, std::string_view owner_name) {
    const std::vector<ShapeInput>& inputs = recipe.inputs;
    const JPH::Mat44* static_linear = recipe.static_sheared ? &recipe.linear : nullptr;
    struct Part { JPH::RefConst<JPH::Shape> shape; JPH::Vec3 position; JPH::Quat rotation; };
    // the body is what filters, so its colliders agree on the layer and the mask
    for (const ShapeInput& in : inputs)
        if (in.c.layer != inputs.front().c.layer || in.c.collides_with != inputs.front().c.collides_with) {
            error = "the colliders of one body share one layer and mask: collider " + std::to_string(in.collider.index) + " differs from collider " + std::to_string(inputs.front().collider.index);
            return nullptr;
        }
    std::vector<Part> parts;
    for (const ShapeInput& in : inputs) {
        const JPH::Mat44 collider_rt = JPH::Mat44::sRotationTranslation(to_jolt(in.c.rotation).Normalized(), to_jolt(in.c.center));
        const bool use_static_leaf = static_linear != nullptr && (in.c.shape == ShapeKind::Box || in.c.shape == ShapeKind::Sphere || in.c.shape == ShapeKind::Capsule ||
                                                                  in.c.shape == ShapeKind::Cylinder || in.c.shape == ShapeKind::Convex || in.c.shape == ShapeKind::Mesh);
        if (use_static_leaf && (in.c.shape == ShapeKind::Convex || in.c.shape == ShapeKind::Mesh)) {
            if (in.missing != nullptr) { error = in.missing; return nullptr; }
            const ShapeData& d = *in.geometry.data;
            if (d.points.empty()) { error = "its mesh has no points"; return nullptr; }
            const JPH::Mat44 m = (*static_linear) * in.local * collider_rt;
            JPH::Vec3 position;
            JPH::Quat rotation;
            JPH::RefConst<JPH::Shape> s = build_static_leaf(in.c.shape, in.c.size, 0, in.c.density, in.collider.id(), m, nullptr, owner_name, position, rotation, error, d.points, d.indices);
            if (s == nullptr) return nullptr;
            parts.push_back(Part{s, position, rotation});
            continue;
        }
        if (use_static_leaf && in.c.shape != ShapeKind::Convex && in.c.shape != ShapeKind::Mesh) {
            const JPH::Mat44 m = (*static_linear) * in.local * collider_rt;
            JPH::Vec3 position;
            JPH::Quat rotation;
            JPH::RefConst<JPH::Shape> s = build_static_leaf(in.c.shape, in.c.size, 0, in.c.density, in.collider.id(), m, nullptr, owner_name, position, rotation, error);
            if (s == nullptr) return nullptr;
            parts.push_back(Part{s, position, rotation});
            continue;
        }
        const JPH::Mat44 m = (static_linear != nullptr ? *static_linear : JPH::Mat44::sScale(recipe.scale)) * in.local * collider_rt;
        JPH::Vec3 position, scale;
        JPH::Quat rotation;
        decompose_rt(m, position, rotation, scale);
        JPH::RefConst<JPH::Shape> s = leaf(in, scale, recipe.motion, error);
        if (s == nullptr) return nullptr;
        parts.push_back(Part{s, position, rotation});
    }
    if (parts.empty()) { error = "a body without colliders"; return nullptr; }
    const bool placed = !parts.front().position.IsNearZero(0) || !parts.front().rotation.IsClose(JPH::Quat::sIdentity(), 0);
    if (parts.size() == 1 && !placed) return parts.front().shape;
    if (parts.size() == 1) {
        JPH::RotatedTranslatedShapeSettings s(parts.front().position, parts.front().rotation, parts.front().shape);
        return make(s, error);
    }
    JPH::StaticCompoundShapeSettings compound;
    for (const Part& p : parts) compound.AddShape(p.position, p.rotation, p.shape.GetPtr());
    return make(compound, error);
}

}  // namespace

JPH::RefConst<JPH::Shape> build_shape(const ShapeRecipe& recipe, std::string& error, std::string_view owner_name) {
    JAGE_PROFILE_ZONE("physics.shape", "physics");
    JPH::RefConst<JPH::Shape> shape = body_shape(recipe, error, owner_name);
    const Vec3 com = recipe.center_of_mass;
    if (shape == nullptr || (com.x == 0 && com.y == 0 && com.z == 0)) return shape;
    JPH::OffsetCenterOfMassShapeSettings off(to_jolt(com), shape);
    const JPH::ShapeSettings::ShapeResult r = off.Create();
    return r.IsValid() ? r.Get() : shape;
}

bool has_mesh_or_heightfield(const JPH::Shape& shape) noexcept {
    const JPH::EShapeSubType sub = shape.GetSubType();
    if (sub == JPH::EShapeSubType::Mesh || sub == JPH::EShapeSubType::HeightField) return true;
    if (shape.GetType() == JPH::EShapeType::Decorated) {
        const JPH::Shape* inner = static_cast<const JPH::DecoratedShape&>(shape).GetInnerShape();
        return inner != nullptr && has_mesh_or_heightfield(*inner);
    }
    if (shape.GetType() == JPH::EShapeType::Compound) {
        const auto& c = static_cast<const JPH::CompoundShape&>(shape);
        for (JPH::uint i = 0; i < c.GetNumSubShapes(); ++i)
            if (const JPH::Shape* child = c.GetSubShape(i).mShape; child != nullptr && has_mesh_or_heightfield(*child)) return true;
    }
    return false;
}

}  // namespace jage::physics::detail

namespace jage::physics {

bool mesh_collider_builds(ShapeKind shape, Vec3 size, std::span<const Vec3> positions, std::span<const std::uint32_t> indices, std::string& why) {
    detail::ensure_jolt();
    return (shape == ShapeKind::Convex ? detail::hull_shape(positions, detail::to_jolt(size), 1000.0f, 0, why, true) : detail::mesh_shape(positions, indices, detail::to_jolt(size), 0, why)) != nullptr;
}

void bind_mesh(std::uint64_t asset_id, std::span<const Vec3> positions, std::span<const std::uint32_t> indices, MeshOwner owner) {
    const std::uint64_t id = detail::content_of(positions, indices);
    const std::lock_guard<std::mutex> lock(detail::g_meshes_mutex);
    detail::g_failed_meshes.erase(asset_id);
    detail::BoundMesh& m = detail::g_meshes[asset_id];
    if (m.refreshing || m.geometry.id != id) detail::mesh_changed();
    m.refreshing = false;
    if (owner == MeshOwner::Caller) m.caller = true;
    if (m.geometry.id == id) return;
    m.geometry = {std::make_shared<const ShapeData>(ShapeData{{positions.begin(), positions.end()}, {indices.begin(), indices.end()}, {}, 0, 1}), nullptr, id};
}

std::vector<std::uint64_t> scene_mesh_ids() {
    const std::lock_guard<std::mutex> lock(detail::g_meshes_mutex);
    std::vector<std::uint64_t> out;
    for (const auto& [id, m] : detail::g_meshes) if (!m.caller) out.push_back(id);
    return out;
}

std::size_t release_unused_meshes(scene::AssetUsers& users, std::span<ecs::World* const> counted) {
    // a world that steps without a scene flow still names its colliders' meshes
    for (ecs::World* w : detail::table_worlds()) if (std::find(counted.begin(), counted.end(), w) == counted.end()) scene::count_asset_users(*w, users);
    const std::lock_guard<std::mutex> lock(detail::g_meshes_mutex);
    const std::size_t freed = std::erase_if(detail::g_meshes, [&](const auto& m) { return !m.second.caller && users.unused(m.first) && !detail::g_held_meshes.contains(m.first); });
    if (freed != 0) detail::mesh_changed();
    return freed;
}

MeshHold::MeshHold(std::vector<std::uint64_t> ids) : ids_(std::move(ids)) {
    const std::lock_guard<std::mutex> lock(detail::g_meshes_mutex);
    for (const std::uint64_t id : ids_) ++detail::g_held_meshes[id];
}
MeshHold::~MeshHold() {
    const std::lock_guard<std::mutex> lock(detail::g_meshes_mutex);
    for (const std::uint64_t id : ids_)
        if (const auto it = detail::g_held_meshes.find(id); it != detail::g_held_meshes.end() && --it->second == 0) detail::g_held_meshes.erase(it);
}

void set_mesh_binder(std::function<bool(std::uint64_t asset_id)> binder) {
    const std::lock_guard<std::mutex> lock(detail::g_binder_mutex);
    detail::g_binder = std::move(binder);
    detail::g_unbindable.clear();
    const std::lock_guard meshes(detail::g_meshes_mutex);
    detail::g_failed_meshes.clear();
    detail::mesh_changed();
}

bool mesh_bound(std::uint64_t asset_id) {
    const std::lock_guard<std::mutex> lock(detail::g_meshes_mutex);
    return detail::g_meshes.contains(asset_id);
}

std::size_t bound_mesh_count() {
    const std::lock_guard<std::mutex> lock(detail::g_meshes_mutex);
    return detail::g_meshes.size();
}

bool shape_triangles(ecs::World& world, ecs::Entity entity, std::vector<Vec3>& triangles) {
    triangles.clear();
    detail::Table* t = detail::find_table(world);
    const ecs::Entity body = body_of(world, entity);
    if (t == nullptr || !t->system || !body.valid()) return false;
    const auto it = t->bodies.find(body.id());
    if (it == t->bodies.end()) return false;
    JPH::BodyLockRead lock(t->system->GetBodyLockInterfaceNoLock(), it->second.id);
    if (!lock.Succeeded()) return false;
    const JPH::Body& b = lock.GetBody();
    const detail::OriginFrame frame(world, it->second.recipe->plane_2d);
    detail::world_triangles(*b.GetShape(), b.GetCenterOfMassPosition(), b.GetRotation(), frame, triangles);
    return true;
}

}  // namespace jage::physics
