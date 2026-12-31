#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/csg.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Greybox brushes (manual 34, "Greybox brushes"): CsgBrush entities under a CsgCombine root, combined in hierarchy order.
namespace jage::csg {

enum class CsgBrushShape : std::uint8_t { Box = 0, Cylinder = 1, Sphere = 2, Cone = 3, Wedge = 4, Stairs = 5, Polygon = 6 };
enum class CsgBrushOp : std::uint8_t { Add = 0, Subtract = 1, Intersect = 2 };
enum class CsgCollider : std::uint8_t { None = 0, Exact = 1, Convex = 2 };
enum class CsgUv : std::uint8_t { Shape = 0, Box = 1, Triplanar = 2 };  // Shape: the primitive's own metre UVs
enum class CsgUvSpace : std::uint8_t { Object = 0, World = 1 };

// One face group of a brush: its material slot in the combine's list and its UV projection.
struct CsgFace {
    std::uint32_t material = 0;
    CsgUv projection = CsgUv::Shape;
    CsgUvSpace space = CsgUvSpace::Object;
    float scale = 1;                 // metres per UV unit
    schema::Vec2 offset{0, 0};
};

// The root of a greybox: its children (brushes and nested combines) combine in hierarchy order into one mesh.
struct CsgCombine {
    CsgBrushOp operation = CsgBrushOp::Add;     // nested in another combine
    float smoothing_angle = -1;                 // degrees; below 0 the shapes' normals stay
    CsgCollider collider = CsgCollider::None;
    schema::Buffer<schema::AssetRef<CsgMaterialTag>, 8> materials;  // material per slot
    CsgFace uv{};                               // faces without their own entry
    CsgUvLayout uv_layout = CsgUvLayout::Upright;  // of every face below the root
    schema::StringId bake_path{};               // the static mesh csg.bake writes, relative to assets/ (default csg/<name>.glb)
};

// A brush: a shape with its parameters, the operation it applies to the result so far and its per-face settings.
struct CsgBrush {
    CsgBrushShape shape = CsgBrushShape::Box;
    CsgBrushOp operation = CsgBrushOp::Add;
    schema::Vec3 size{1, 1, 1};                 // box, wedge, stairs: size; sphere: diameter in x; cylinder, cone: diameter in x, height in y; polygon: height in y
    std::uint32_t segments = 16;
    std::uint32_t steps = 4;
    schema::Buffer<schema::Vec2, 16> points;    // polygon: the outline on the xz floor
    schema::Buffer<CsgFace, 6> faces;           // per face group (face_count); missing entries take the combine's uv
};

void link_csg_brushes() noexcept;

// Face groups: box and stairs +x, -x, +y, -y, +z, -z; wedge +x, -x, slope, bottom, back; cylinder, cone and polygon side, top, bottom; sphere one.
[[nodiscard]] std::uint32_t face_count(CsgBrushShape shape) noexcept;
[[nodiscard]] const char* face_name(CsgBrushShape shape, std::uint32_t face) noexcept;

// How a brush's pictures lie; `cut`: its faces end up looking into the opening the brush cuts, so an Upright picture turns with them.
struct BrushPictures { CsgUvLayout layout = CsgUvLayout::Upright; bool cut = false; };

// A brush as a mesh in its own frame: one submesh per face group, materials[i] the group's slot, UVs by the group's projection
// (`to_world` places Space::World projections); then the closed solid.
[[nodiscard]] bool brush_mesh(const CsgBrush& brush, const CsgFace& defaults, const Mat4d& to_world, Mesh& out, std::string& error, BrushPictures pictures = {});
[[nodiscard]] bool brush_solid(const CsgBrush& brush, const CsgFace& defaults, const Mat4d& to_world, Solid& out, std::string& error, BrushPictures pictures = {});

// A combine tree copied out of a document or a world, so a job evaluates it without touching either.
struct CsgNode {
    bool combine = false;
    CsgBrush brush{};
    CsgBrushOp operation = CsgBrushOp::Add;
    Mat4d local, world;                         // to the parent node; to the world
    std::uint64_t entity = 0;                   // local id value or ecs entity id
    std::vector<CsgNode> children;              // in hierarchy order
};
struct CsgTree {
    CsgCombine settings{};
    CsgNode root;
    [[nodiscard]] std::uint64_t hash() const;   // every input of the result
};

// A combine starts with its first child whatever that child's operation, each later child applies its own;
// a brush starts with its shape and its children apply to it; disabled entities below the root and children without CSG are left out.
[[nodiscard]] bool tree_from_document(const scene::Document& doc, scene::LocalId combine, CsgTree& out, std::string& error);
[[nodiscard]] bool tree_from_world(ecs::World& world, ecs::Entity combine, CsgTree& out, std::string& error);
[[nodiscard]] Solid evaluate(const CsgTree& tree);  // in the combine's frame
[[nodiscard]] bool evaluate_combine(const scene::Document& doc, scene::LocalId combine, Solid& out, std::string& error);
// The result as the mesh the viewport, the renderer and the bake take (smoothing applied).
[[nodiscard]] bool combine_mesh(const CsgTree& tree, const Solid& result, Mesh& out, std::string& error);

// Reading the components of a document entity (false when absent).
[[nodiscard]] bool read_brush(const scene::Document& doc, scene::LocalId id, CsgBrush& out);
[[nodiscard]] bool read_combine(const scene::Document& doc, scene::LocalId id, CsgCombine& out);
[[nodiscard]] scene::LocalId combine_of(const scene::Document& doc, scene::LocalId id);  // the nearest CsgCombine at or above id
[[nodiscard]] core::json::Value to_json(const CsgBrush& brush);
[[nodiscard]] core::json::Value to_json(const CsgCombine& combine);

// Colliders from a result: Exact the triangles, Convex one hull per connected part.
[[nodiscard]] ColliderShapes collider_from(const Solid& result, const Mesh& mesh, CsgCollider mode);

// Snapping: a value or point to the grid step; the offset that moves `vertices`' nearest vertex to `target` onto it.
[[nodiscard]] double snap(double value, double step) noexcept;
[[nodiscard]] Vec3d snap(const Vec3d& p, double step) noexcept;
[[nodiscard]] bool vertex_snap_offset(const std::vector<Vec3d>& vertices, const Vec3d& target, Vec3d& offset) noexcept;
[[nodiscard]] std::vector<Vec3d> brush_world_vertices(const CsgBrush& brush, const Mat4d& to_world);

// The runtime: rebuilds every CsgCombine whose tree changed as a job and hands the mesh to set_render_mesh with the slot materials.
// True while a changed tree's result is not ready (never with `wait`).
bool update_combines(ecs::World& world, bool wait = false);
[[nodiscard]] bool has_unstarted_combines(ecs::World& world);
// Entities of `to` built again for entities `from` lost (by StableId; `from` may be `to`) keep their results and running jobs.
void adopt_combines(ecs::World& from, ecs::World& to);
void release_combines(ecs::World& world);
[[nodiscard]] const Mesh* combine_result(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity combine, std::uint64_t* hash = nullptr);
[[nodiscard]] const ColliderShapes* combine_collider(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity combine);
// Where a combine's result stands: a nested combine has none (its root holds it), a failed one was reported by the CSG once.
enum class CombineStatus : std::uint8_t { NotACombine, Nested, Pending, Failed, Ready };
[[nodiscard]] CombineStatus combine_status(ecs::World& world, ecs::Entity combine);

[[nodiscard]] Mat4d to_mat4d(const scene::Mat4& m) noexcept;

}  // namespace jage::csg

JAGE_SCHEMA_TRAITS_NAMED(jage::csg::CsgFace, "CsgFace");
JAGE_SCHEMA_TRAITS_NAMED(jage::csg::CsgCombine, "CsgCombine");
JAGE_SCHEMA_TRAITS_NAMED(jage::csg::CsgBrush, "CsgBrush");

JAGE_FP_STRICT_END
