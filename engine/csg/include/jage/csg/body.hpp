#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/csg/csg.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// CsgBody: a carvable, destructible body at run time (manual 34, "CsgBody"); every operation is logged and replicable.
namespace jage::csg {

struct CsgMeshTag { static constexpr std::string_view name = "mesh"; };          // the renderer's mesh asset tag
struct CsgMaterialTag { static constexpr std::string_view name = "material"; };  // the renderer's material asset tag

enum class CsgShapeKind : std::uint8_t { Sphere = 0, Box = 1, Cylinder = 2, Cone = 3, Mesh = 4 };
enum class CsgColliderMode : std::uint8_t { Exact = 0, Convex = 1, Keep = 2 };
enum class CsgWhenEmpty : std::uint8_t { Destroy = 0, Disable = 1, Keep = 2 };
enum class CsgOp : std::uint8_t { Union = 0, Subtract = 1, Intersect = 2 };
enum class CsgProjection : std::uint8_t { Box = 0, Triplanar = 1 };
enum class CsgSpace : std::uint8_t { Object = 0, World = 1 };

// A shape: box size, sphere diameter in x, cylinder and cone diameter in x and height in y, or a closed mesh asset.
struct CsgShape {
    CsgShapeKind kind = CsgShapeKind::Sphere;
    schema::Vec3 size{1, 1, 1};
    std::uint32_t segments = 24;
    schema::AssetRef<CsgMeshTag> mesh{};
};

// A pose as the three axis columns and the origin of a 3x4 matrix, in single precision so server and clients build the same one.
struct CsgPose {
    schema::Vec3 x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1}, origin{0, 0, 0};
};

struct CsgBody {
    CsgShape source{CsgShapeKind::Box, {1, 1, 1}, 24, {}};
    schema::AssetRef<CsgMaterialTag> material{};           // slot 0: the source's faces
    schema::AssetRef<CsgMaterialTag> interior_material{};  // slot 1: the faces carving leaves
    CsgColliderMode collider = CsgColliderMode::Exact;
    CsgWhenEmpty when_empty = CsgWhenEmpty::Destroy;
    CsgProjection projection = CsgProjection::Box;
    CsgSpace uv_space = CsgSpace::Object;
    CsgUvLayout uv_layout = CsgUvLayout::Upright;  // of the source's faces and of cut faces
    float uv_scale = 1;              // metres per UV unit on cut faces
    float smoothing_angle = -1;      // degrees; below 0 the stored normals stay
    float density = 0;               // kg per cubic metre; 0: no mass
    float min_volume = 1e-6f;        // a body below it is empty
    // written by the CSG system
    std::uint32_t sequence = 0;      // operations applied
    float volume = 0;
    float mass = 0;
    std::uint32_t parts = 0;         // connected components
};

// Raised on the body's world (take_events) and sent server to clients in a networked world.
struct CsgCarved { schema::EntityRef body{}; std::uint32_t sequence = 0; CsgOp op = CsgOp::Subtract; float volume = 0; float removed = 0; };
struct CsgEmptied { schema::EntityRef body{}; std::uint32_t sequence = 0; };
struct CsgSplit { schema::EntityRef body{}; std::uint32_t sequence = 0; std::uint32_t parts = 0; };
// One logged operation: what replication carries (route server to clients).
struct CsgOperation { schema::EntityRef body{}; std::uint32_t sequence = 0; CsgOp op = CsgOp::Subtract; CsgShape shape{}; CsgPose pose{}; };

void link_csg_components() noexcept;

// The physics-neutral collider of a body (the physics layer builds its shapes from it).
struct ColliderShapes {
    CsgColliderMode mode = CsgColliderMode::Exact;
    std::uint64_t version = 0;                  // of the content: the same arrays have the same version in every world
    std::vector<Vec3> vertices;                 // Exact: the result's triangles
    std::vector<std::uint32_t> indices;
    std::vector<std::vector<Vec3>> hulls;       // Convex: one point set per connected component, each its convex hull
};

struct BodyEvent { enum class Kind : std::uint8_t { Carved, Emptied, Split } kind = Kind::Carved; ecs::Entity body{}; std::uint32_t sequence = 0; CsgOp op = CsgOp::Subtract; float volume = 0, removed = 0; std::uint32_t parts = 0; };

// Queues an operation with a shape posed in world space; returns the sequence the operation will carry (0: not a body, or a shape or pose that is not finite).
std::uint32_t carve(ecs::World& world, ecs::Entity body, CsgOp op, const CsgShape& shape, const Mat4d& shape_to_world);
// Applies a logged operation (a client receiving the server's): in sequence order, duplicates ignored, gaps held back.
bool apply_operation(ecs::World& world, ecs::Entity body, const CsgOperation& operation);
void reset(ecs::World& world, ecs::Entity body);  // back to the source, the log cleared

// The CSG system: pending operations as one job per body, then mesh, collider, mass and events; `wait` finishes every job.
void update(ecs::World& world, bool wait = false);
[[nodiscard]] bool has_unstarted_bodies(ecs::World& world);
void release(ecs::World& world);

[[nodiscard]] const Mesh* body_mesh(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity body, std::uint64_t* version = nullptr);
[[nodiscard]] const ColliderShapes* body_collider(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity body);
// The collider of a CsgBody or a CsgCombine to keep: it stays as it is when the result changes; null without a result.
[[nodiscard]] std::shared_ptr<const ColliderShapes> shared_collider(ecs::World& world, ecs::Entity entity);
[[nodiscard]] std::vector<CsgOperation> operations(ecs::World& world, ecs::Entity body);  // the log, in sequence order
[[nodiscard]] std::uint64_t result_hash(ecs::World& world, ecs::Entity body);
[[nodiscard]] std::vector<BodyEvent> take_events(ecs::World& world);

// Meshes the renderer glue draws: a CsgBody's result or any mesh a subsystem sets (the editor's CSG brushes), as render children of
// the entity, one per submesh, submesh i with materials[slot i] (asset ids; a slot past the list draws with the last one).
void set_render_mesh(ecs::World& world, ecs::Entity entity, Mesh mesh, std::vector<std::uint64_t> slot_materials);
void clear_render_mesh(ecs::World& world, ecs::Entity entity);
// The render children of an entity, one list per world whatever number of renderers draws it; pruning destroys those whose mesh is gone.
[[nodiscard]] std::vector<ecs::Entity>& render_children(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity entity);
void prune_render_children(ecs::World& world);
struct RenderMesh { const Mesh* mesh = nullptr; std::span<const std::uint64_t> materials; std::uint64_t version = 0; };
[[nodiscard]] std::vector<std::pair<ecs::Entity, RenderMesh>> render_meshes(ecs::World& world);
// A world's render table identity: a released world's token is never alive again, whatever address the next world has.
[[nodiscard]] std::uint64_t render_token(ecs::World& world);
[[nodiscard]] bool render_token_alive(std::uint64_t token);
[[nodiscard]] std::vector<CsgOperation> operations_after(ecs::World& world, ecs::Entity body, std::uint32_t sequence);

// Mesh assets for CsgShapeKind::Mesh: a renderer binds what its project names, physics::bind_document_meshes what a document names.
void bind_mesh(std::uint64_t asset_id, const assets::MeshPrimitive& primitive);
void bind_mesh(std::uint64_t asset_id, Solid solid);
[[nodiscard]] bool find_mesh(std::uint64_t asset_id, Solid& out);
[[nodiscard]] bool mesh_bound(std::uint64_t asset_id);
// Somebody read the mesh and it does not bind: with `why` the first body that names it says so, without it the caller does. True for the first
// refusal only. A mesh that is bound stays bound.
bool refuse_mesh(std::uint64_t asset_id, std::string why = {});
[[nodiscard]] bool mesh_refused(std::uint64_t asset_id);
// Asked on the thread of update() for a mesh nobody bound that a body or a cut of a simulated world names, once per world and mesh:
// binds it, or answers why not. Empty while a MeshRead of it lives, which with `now` (the bodies of a snapshot) is an import's alone.
void set_mesh_binder(std::function<std::string(std::uint64_t asset_id, bool now)> binder);
// Somebody reads the mesh: while one of these lives and it is not bound, the bodies and cuts of a simulated world that name it wait.
class MeshRead {
public:
    explicit MeshRead(std::uint64_t asset_id);
    ~MeshRead();
    MeshRead(const MeshRead&) = delete;
    MeshRead& operator=(const MeshRead&) = delete;
    bool refuse(std::string why = {}) const;  // refuse_mesh for this read, unless another binder was set since: that one is asked anew
private:
    std::uint64_t id_, binder_;
};
[[nodiscard]] bool reads_mesh(std::uint64_t asset_id);  // one lives and the mesh is not bound
// The body has no result yet: its mesh is read, or what a snapshot said was cut from it is carved again.
[[nodiscard]] bool awaits_mesh(ecs::World& world, ecs::Entity body);
[[nodiscard]] bool named_unbound_mesh(ecs::World& world, ecs::Entity body);  // the body is empty for that reason, and a message named it

[[nodiscard]] Solid shape_solid(const CsgShape& shape, std::uint32_t material, CsgUvLayout layout = CsgUvLayout::Legacy);  // a mesh keeps its own UVs
[[nodiscard]] Mat4d pose_matrix(const CsgPose& pose);
[[nodiscard]] CsgPose pose_of(const Mat4d& m);

}  // namespace jage::csg

template <> struct jage::schema::EnumTraits<jage::csg::CsgUvLayout> {
    static constexpr std::string_view name = "CsgUvLayout";
    static inline const ::jage::schema::EnumEntry entries[] = {{"Upright", 0}, {"Legacy", 1}};
};
JAGE_SCHEMA_TRAITS_NAMED(jage::csg::CsgShape, "CsgShape");
JAGE_SCHEMA_TRAITS_NAMED(jage::csg::CsgPose, "CsgPose");
JAGE_SCHEMA_TRAITS_NAMED(jage::csg::CsgBody, "CsgBody");
JAGE_SCHEMA_TRAITS_NAMED(jage::csg::CsgCarved, "CsgCarved");
JAGE_SCHEMA_TRAITS_NAMED(jage::csg::CsgEmptied, "CsgEmptied");
JAGE_SCHEMA_TRAITS_NAMED(jage::csg::CsgSplit, "CsgSplit");
JAGE_SCHEMA_TRAITS_NAMED(jage::csg::CsgOperation, "CsgOperation");

JAGE_FP_STRICT_END
