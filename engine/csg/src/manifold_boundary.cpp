// The Manifold and Clipper2 boundary: compiled with exceptions because a dependency may throw (allocation, Clipper2's range checks).
#include <algorithm>
#include <exception>
#include <limits>
#include <utility>
#include <vector>

#include <manifold/cross_section.h>
#include <manifold/manifold.h>

#include "boundary.hpp"
#include "jage/core/exceptions.hpp"

#if !JAGE_HAS_EXCEPTIONS
#error "manifold_boundary.cpp is the Manifold exception boundary and compiles with exceptions (jage_exception_boundary)"
#endif

namespace jage::csg::detail {

struct Handle { manifold::Manifold m; bool subtraction_faces = false; };

void HandleDeleter::operator()(Handle* h) const noexcept { delete h; }

namespace {

const char* error_name(manifold::Manifold::Error e) {
    using E = manifold::Manifold::Error;
    switch (e) {
        case E::NoError: return "no error";
        case E::NonFiniteVertex: return "a vertex is not finite";
        case E::NotManifold: return "the mesh is not a closed manifold (open or non-manifold edges)";
        case E::VertexOutOfBounds: return "a triangle names a vertex out of range";
        case E::PropertiesWrongLength: return "the vertex properties do not match the property count";
        case E::MissingPositionProperties: return "fewer than three properties per vertex";
        case E::MergeVectorsDifferentLengths: return "the merge vectors differ in length";
        case E::MergeIndexOutOfBounds: return "a merge index is out of range";
        case E::TransformWrongLength: return "a run transform has the wrong length";
        case E::RunIndexWrongLength: return "the run index has the wrong length";
        case E::FaceIDWrongLength: return "the face ids have the wrong length";
        case E::InvalidConstruction: return "invalid construction parameters";
        case E::ResultTooLarge: return "the result is too large";
        case E::InvalidTangents: return "invalid halfedge tangents";
        case E::Cancelled: return "cancelled";
    }
    return "unknown error";
}

template <typename F>
auto guarded(std::string& error, F&& f) -> decltype(f()) {
    try {
        return f();
    } catch (const std::exception& e) {
        error = std::string("Manifold: ") + e.what();
    } catch (...) {
        error = "Manifold: an exception of an unknown type";
    }
    return decltype(f()){};
}

Owned wrap(manifold::Manifold m, std::string& error, bool subtraction_faces = false) {
    const manifold::Manifold::Error e = m.Status();
    if (e != manifold::Manifold::Error::NoError) { error = error_name(e); return nullptr; }
    return Owned(new Handle{std::move(m), subtraction_faces});
}

// Manifold reverses the winding of a cutter but treats its shading frame as ordinary properties.
manifold::Manifold operand(const Handle& h, bool subtract) {
    constexpr int properties = kProps - 3;  // SetProperties leaves out xyz
    if (subtract == h.subtraction_faces || h.m.NumProp() != properties) return h.m;
    return h.m.SetProperties(properties, [](double* out, manifold::vec3, const double* in) {
        std::copy_n(in, properties, out);
        for (const auto i : {kNormal, kNormal + 1, kNormal + 2, kTangent + 3}) out[i - 3] = -out[i - 3];
    });
}

manifold::OpType op_of(BoolOp op) { return op == BoolOp::Add ? manifold::OpType::Add : op == BoolOp::Subtract ? manifold::OpType::Subtract : manifold::OpType::Intersect; }

}  // namespace

Owned from_mesh(const Mesh64& mesh, bool merge, std::uint32_t& original_id, std::string& error) {
    return guarded(error, [&]() -> Owned {
        manifold::MeshGL64 gl;
        gl.numProp = mesh.num_prop;
        gl.vertProperties = mesh.vert;
        gl.triVerts.assign(mesh.tri.begin(), mesh.tri.end());
        gl.mergeFromVert.assign(mesh.merge_from.begin(), mesh.merge_from.end());
        gl.mergeToVert.assign(mesh.merge_to.begin(), mesh.merge_to.end());
        gl.faceID.assign(mesh.face_id.begin(), mesh.face_id.end());
        if (merge) (void)gl.Merge();
        Owned h = wrap(manifold::Manifold(gl), error, mesh.subtraction_faces);
        if (h) original_id = static_cast<std::uint32_t>(h->m.OriginalID());
        return h;
    });
}

Owned empty_solid() { std::string ignored; return guarded(ignored, [] { return Owned(new Handle{manifold::Manifold()}); }); }

Owned copy(const Handle& h) { std::string ignored; return guarded(ignored, [&] { return Owned(new Handle(h)); }); }

Owned boolean(const Handle& a, const Handle& b, BoolOp op, std::string& error) {
    return guarded(error, [&] { return wrap(operand(a, false).Boolean(operand(b, op == BoolOp::Subtract), op_of(op)), error); });
}

Owned batch(std::span<const Handle* const> solids, BoolOp op, std::string& error) {
    return guarded(error, [&] {
        std::vector<manifold::Manifold> list;
        list.reserve(solids.size());
        for (const Handle* h : solids) list.push_back(operand(*h, op == BoolOp::Subtract && !list.empty()));
        return wrap(manifold::Manifold::BatchBoolean(list, op_of(op)), error);
    });
}

Owned hull_of_points(std::span<const double> xyz, std::string& error) {
    return guarded(error, [&] {
        std::vector<manifold::vec3> pts;
        pts.reserve(xyz.size() / 3);
        for (std::size_t i = 0; i + 2 < xyz.size(); i += 3) pts.emplace_back(xyz[i], xyz[i + 1], xyz[i + 2]);
        return wrap(manifold::Manifold::Hull(pts), error);
    });
}

Owned hull_of(const Handle& h, std::string& error) { return guarded(error, [&] { return wrap(h.m.Hull(), error); }); }

Owned transform(const Handle& h, const Affine& m, std::string& error) {
    return guarded(error, [&] {
        const manifold::mat3x4 t({m[0], m[1], m[2]}, {m[3], m[4], m[5]}, {m[6], m[7], m[8]}, {m[9], m[10], m[11]});
        return wrap(h.m.Transform(t), error, h.subtraction_faces);
    });
}

Owned trim_by_plane(const Handle& h, const std::array<double, 3>& normal, double offset, std::string& error) {
    return guarded(error, [&] { return wrap(h.m.TrimByPlane({normal[0], normal[1], normal[2]}, offset), error); });
}

bool split_by_plane(const Handle& h, const std::array<double, 3>& normal, double offset, Owned& above, Owned& below, std::string& error) {
    return guarded(error, [&] {
        std::pair<manifold::Manifold, manifold::Manifold> parts = h.m.SplitByPlane({normal[0], normal[1], normal[2]}, offset);
        above = wrap(std::move(parts.first), error);
        below = above ? wrap(std::move(parts.second), error) : nullptr;
        return above != nullptr && below != nullptr;
    });
}

bool decompose(const Handle& h, std::vector<Owned>& parts, std::string& error) {
    return guarded(error, [&] {
        parts.clear();
        for (manifold::Manifold& m : h.m.Decompose()) {
            Owned p = wrap(std::move(m), error);
            if (!p) return false;
            parts.push_back(std::move(p));
        }
        return true;
    });
}

Owned extrude(std::span<const std::vector<std::array<double, 2>>> polygons, double height, std::string& error) {
    return guarded(error, [&]() -> Owned {
        manifold::Polygons contours;
        for (const std::vector<std::array<double, 2>>& ring : polygons) {
            manifold::SimplePolygon p;
            p.reserve(ring.size());
            for (const std::array<double, 2>& v : ring) p.emplace_back(v[0], v[1]);
            contours.push_back(std::move(p));
        }
        const manifold::CrossSection section(contours, manifold::CrossSection::FillRule::NonZero);
        if (section.IsEmpty()) { error = "the polygon encloses no area"; return nullptr; }
        // Manifold extrudes its xy plane along +z; (x, y, z) -> (x, z, y) puts it on JAGE's xz floor (Transform re-winds a mirror)
        const manifold::Manifold m = manifold::Manifold::Extrude(section.ToPolygons(), height);
        const manifold::mat3x4 to_y({1, 0, 0}, {0, 0, 1}, {0, 1, 0}, {0, 0, 0});
        return wrap(m.Transform(to_y), error);
    });
}

bool narrow_indices(std::span<const std::uint64_t> in, std::vector<std::uint32_t>& out) {
    out.clear();
    out.reserve(in.size());
    for (const std::uint64_t v : in) {
        if (v > std::numeric_limits<std::uint32_t>::max()) { out.clear(); return false; }
        out.push_back(static_cast<std::uint32_t>(v));
    }
    return true;
}

bool to_mesh(const Handle& h, Mesh64& out, std::string& error) {
    return guarded(error, [&] {
        const manifold::MeshGL64 gl = h.m.GetMeshGL64();
        out.subtraction_faces = h.subtraction_faces;
        out.num_prop = static_cast<std::uint32_t>(gl.numProp);
        out.vert = gl.vertProperties;
        out.run_original_id = gl.runOriginalID;
        if (!narrow_indices(gl.triVerts, out.tri) || !narrow_indices(gl.mergeFromVert, out.merge_from) || !narrow_indices(gl.mergeToVert, out.merge_to) ||
            !narrow_indices(gl.runIndex, out.run_index) || !narrow_indices(gl.faceID, out.face_id)) {
            error = error_name(manifold::Manifold::Error::ResultTooLarge);
            return false;
        }
        return true;
    });
}

double volume(const Handle& h) { std::string ignored; return guarded(ignored, [&] { return h.m.Volume(); }); }
double surface_area(const Handle& h) { std::string ignored; return guarded(ignored, [&] { return h.m.SurfaceArea(); }); }
Box bounds(const Handle& h) {
    std::string ignored;
    return guarded(ignored, [&] {
        const manifold::Box b = h.m.BoundingBox();
        if (h.m.IsEmpty()) return Box{};
        return Box{{b.min.x, b.min.y, b.min.z}, {b.max.x, b.max.y, b.max.z}};
    });
}
bool is_empty(const Handle& h) { std::string ignored; return guarded(ignored, [&] { return h.m.IsEmpty(); }); }
std::size_t triangle_count(const Handle& h) { std::string ignored; return guarded(ignored, [&] { return h.m.NumTri(); }); }
int genus(const Handle& h) { std::string ignored; return guarded(ignored, [&] { return h.m.Genus(); }); }

bool status(const Handle& h, std::string& error) {
    return guarded(error, [&] {
        const manifold::Manifold::Error e = h.m.Status();
        if (e == manifold::Manifold::Error::NoError) return true;
        error = error_name(e);
        return false;
    });
}

const char* manifold_version() noexcept { return JAGE_MANIFOLD_VERSION_STRING; }

bool guard_self_test(std::string& error) {
    return guarded(error, [] {
        std::vector<manifold::vec3> v;
        v.reserve(v.max_size() + 1);
        return true;
    });
}

}  // namespace jage::csg::detail
