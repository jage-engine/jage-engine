#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Constructive solid geometry on Manifold (manual chapter 34): closed solids, booleans, hull, split, trim, cut-face UVs.
namespace jage::csg {

using Vec2 = assets::Vec2;
using Vec3 = assets::Vec3;
using Vec4 = assets::Vec4;
struct Vec3d { double x = 0, y = 0, z = 0; };
// Column-major 4x4 affine transform in double precision.
struct Mat4d {
    std::array<double, 16> m{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    [[nodiscard]] static Mat4d identity() { return {}; }
    [[nodiscard]] static Mat4d translation(const Vec3d& t);
    [[nodiscard]] static Mat4d scaling(const Vec3d& s);
    [[nodiscard]] static Mat4d trs(const Vec3d& t, const Vec4& rotation, const Vec3d& s);  // rotation: unit quaternion xyzw
    [[nodiscard]] Mat4d operator*(const Mat4d& o) const;
    [[nodiscard]] Mat4d inverse() const;
    [[nodiscard]] Vec3d point(const Vec3d& p) const;
    [[nodiscard]] Vec3d direction(const Vec3d& d) const;
};

enum class Op : std::uint8_t { Union = 0, Subtract = 1, Intersect = 2 };
enum class Projection : std::uint8_t { Box = 0, Triplanar = 1 };   // the axis of each triangle's face normal (Box) or of its smooth normals' mean
enum class Space : std::uint8_t { Object = 0, World = 1 };
// Upright: from the lower left corner as one looks at a face, v down. Legacy: from the middle, v up, which mirrors a picture top to bottom.
enum class CsgUvLayout : std::uint8_t { Upright = 0, Legacy = 1 };

struct Bounds { Vec3d min, max; };

constexpr std::uint32_t kKeepMaterial = 0xFFFFFFFFu;  // a cutting shape's faces keep their own material slots

// How the faces a cutting shape contributes get their UVs, tangents and material.
struct CutFaces {
    Projection projection = Projection::Box;
    Space space = Space::Object;
    float scale = 1;                 // metres per UV unit
    Vec2 offset{0, 0};
    std::uint32_t material = kKeepMaterial;  // the interior material slot
    CsgUvLayout layout = CsgUvLayout::Legacy;
    Bounds from{};                   // Upright in Space::Object: the box whose lower left corner the picture starts at
};

// A triangle mesh with shared vertices; one index list per submesh, `materials[i]` the material slot of submesh i.
struct Mesh {
    std::vector<Vec3> positions, normals;
    std::vector<Vec4> tangents;
    std::vector<Vec2> uv0, uv1;
    std::vector<std::vector<std::uint32_t>> submeshes;
    std::vector<std::uint32_t> materials;
    [[nodiscard]] std::size_t triangle_count() const noexcept;
    [[nodiscard]] std::uint64_t hash() const noexcept;
};

namespace detail { struct Handle; struct SolidAccess; }

// A closed, oriented 2-manifold solid (possibly empty); immutable, cheap to copy.
class Solid {
public:
    Solid();
    // From a mesh: refuses open edges, non-manifold edges and degenerate input with the reason in `error`.
    [[nodiscard]] static bool from_mesh(const Mesh& mesh, Solid& out, std::string& error);
    [[nodiscard]] static bool from_primitive(const assets::MeshPrimitive& primitive, std::uint32_t material, Solid& out, std::string& error);

    // Primitives centred on the origin (wedge, stairs and extrusions stand on y = 0), each face with its own UVs in metres and the material.
    [[nodiscard]] static Solid box(const Vec3d& size, std::uint32_t material = 0, CsgUvLayout layout = CsgUvLayout::Legacy);
    [[nodiscard]] static Solid sphere(double radius, int segments = 24, std::uint32_t material = 0, CsgUvLayout layout = CsgUvLayout::Legacy);
    [[nodiscard]] static Solid cylinder(double height, double radius, int segments = 24, std::uint32_t material = 0, CsgUvLayout layout = CsgUvLayout::Legacy);
    [[nodiscard]] static Solid cone(double height, double radius, int segments = 24, std::uint32_t material = 0, CsgUvLayout layout = CsgUvLayout::Legacy);
    [[nodiscard]] static Solid wedge(const Vec3d& size, std::uint32_t material = 0);  // the slope rises from -z to +z
    [[nodiscard]] static Solid stairs(const Vec3d& size, int steps, std::uint32_t material = 0);  // the steps rise towards +z
    // Polygon rings on the xz floor (any orientation, holes by winding), extruded along +y; self-intersections resolved.
    [[nodiscard]] static bool extrusion(std::span<const std::vector<std::array<double, 2>>> rings, double height, std::uint32_t material, Solid& out, std::string& error);
    [[nodiscard]] static bool hull(std::span<const Vec3d> points, Solid& out, std::string& error);

    [[nodiscard]] Solid transformed(const Mat4d& m) const;
    [[nodiscard]] Solid with_material(std::uint32_t material) const;
    [[nodiscard]] Solid with_cut_faces(const CutFaces& cut, const Mat4d& to_world, Op op) const;  // the faces as a cutting shape contributes them
    [[nodiscard]] Solid hull() const;
    [[nodiscard]] Solid trimmed(const Vec3d& normal, double offset) const;  // keeps the side the normal points to
    void split(const Vec3d& normal, double offset, Solid& above, Solid& below) const;
    [[nodiscard]] std::vector<Solid> decompose() const;  // connected components

    [[nodiscard]] bool empty() const;
    [[nodiscard]] double volume() const;
    [[nodiscard]] double surface_area() const;
    [[nodiscard]] Bounds bounds() const;
    [[nodiscard]] std::size_t triangle_count() const;
    [[nodiscard]] int genus() const;
    [[nodiscard]] bool valid(std::string& error) const;  // false after a failed operation, with its reason
    // Submeshes by ascending material slot, triangles in canonical order; smoothing_angle >= 0 recomputes normals and tangents.
    [[nodiscard]] bool to_mesh(Mesh& out, std::string& error, float smoothing_angle = -1) const;

private:
    friend struct detail::SolidAccess;
    std::shared_ptr<detail::Handle> h_;
    std::string error_;
};

[[nodiscard]] Solid boolean(const Solid& a, const Solid& b, Op op);
[[nodiscard]] Solid batch(std::span<const Solid> solids, Op op);  // n-ary: Union of all, the first minus the rest, or the common part
// `target` op `tool` where the tool's faces become cut faces: projected UVs, tangents and the interior material.
[[nodiscard]] Solid carve(const Solid& target, const Solid& tool, Op op, const CutFaces& cut, const Mat4d& target_to_world);

// Normals split where faces meet at more than `angle` degrees, angle-weighted inside a smooth group; then tangents from uv0.
void smooth_normals(Mesh& mesh, float angle);
void compute_tangents(Mesh& mesh);
// The mesh as a model of one node and one primitive per submesh (export, bake); material names "material_<slot>".
[[nodiscard]] assets::Model to_model(const Mesh& mesh, std::string_view name);

// An operation off the main thread on the job system: poll done(), then take the result.
class Task {
public:
    [[nodiscard]] bool done() const noexcept { return state_ == nullptr || state_->counter.done(); }
    void wait();                     // helps the job system until done; never on a job worker
    [[nodiscard]] Solid take();      // the result once done
    [[nodiscard]] bool valid() const noexcept { return state_ != nullptr; }
private:
    friend Task submit(std::function<Solid()> work, std::string_view name);
    struct State { jobs::Counter counter; Solid result; std::atomic<unsigned> worker{0}; };
    std::shared_ptr<State> state_;
public:
    [[nodiscard]] unsigned ran_on_worker() const noexcept { return state_ ? state_->worker.load() : 0; }
};
[[nodiscard]] Task submit(std::function<Solid()> work, std::string_view name = "csg.task");

// A solid from a JSON tree (manual 34, "Trees"): primitives, mesh files, union, subtract, intersect, hull and trim nodes.
[[nodiscard]] bool solid_from_json(const core::json::Value& node, Solid& out, std::string& error);
// The model files the trees of a JSON document open by path (their "mesh" nodes), for `jage build`; a tree may stand below any member, a document with a "format" has none.
void tree_mesh_files(const core::json::Value& document, std::vector<std::string>& out);

[[nodiscard]] const char* manifold_version() noexcept;

}  // namespace jage::csg

JAGE_FP_STRICT_END
