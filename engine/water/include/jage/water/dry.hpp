#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets { class Database; }
namespace jage::scene { class Project; }

// Volumes the ocean stays out of (manual 37, "Dry volumes"): the component, its mesh and mask fields, the index that the renderer and
// the CPU sampler read alike, and the masks made from ground below the sea.
namespace jage::water {

struct WaterMeshTag { static constexpr std::string_view name = "mesh"; };
struct WaterMaskTag { static constexpr std::string_view name = "texture"; };

enum class ExcluderShape : std::uint8_t { Box = 0, Mesh = 1, Mask = 2 };

enum class ExcluderWaters : std::uint8_t { Sea = 0, All = 1, Off = 2 };

// Touching volumes overlap by kDryJoin.
inline constexpr float kDryJoin = 0.01f;  // m
struct WaterExcluder {
    ExcluderShape shape = ExcluderShape::Box;
    ExcluderWaters waters = ExcluderWaters::Sea;
    bool outline = false;
    schema::Vec3 center{};                   // m in the entity's space, the middle of a box or a mask and a mesh's own origin
    schema::Vec3 size{10, 10, 10};           // Box: m a side; Mask: x and z the mask's rectangle, y its height range
    schema::AssetRef<WaterMeshTag> mesh{};   // Mesh: a closed mesh, its own size
    schema::AssetRef<WaterMaskTag> mask{};   // Mask: a texture seen from above, dry where its red is 0.5 or more
};

struct HullMesh {
    std::vector<schema::Vec3> positions;
    std::vector<std::uint32_t> indices;
};
[[nodiscard]] bool close_hull(const HullMesh& source, HullMesh& closed, std::string& error, bool allow_closed_parts = false);
[[nodiscard]] bool hull_outline(const HullMesh& source, HullMesh& closed, std::string& error);
[[nodiscard]] bool read_hull(assets::Database& db, std::uint64_t asset, HullMesh& source, std::string& error);

// A shape as bytes on a grid, x fastest, then y, then z; dry from 127.5 up. A mask is one layer with its texels' centres inside the
// rectangle; a mesh is its distance to the surface at the grid's nodes, 0 and 255 a band of two cells away.
struct DryField {
    std::uint32_t nx = 0, ny = 1, nz = 0;
    schema::Vec3 lo{}, hi{};                 // Mesh: the grid's box in the mesh's space
    std::vector<std::uint8_t> cells;
};
inline constexpr std::size_t kMaxFieldBytes = std::size_t{128} << 20;  // all fields of a world's volumes
inline constexpr std::uint32_t kMaxMaskSide = 4096;
inline constexpr std::uint32_t kMeshFieldSide = 160;           // cells along a mesh's longest side at most
inline constexpr std::uint32_t kMeshFieldCells = 320 * 1024;   // nodes of a mesh's grid at most
[[nodiscard]] bool make_mask_field(std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> coverage, DryField& out, std::string& error);
// false for a mesh whose floors and ceilings leave a vertical line through it open, without a volume or not finite
[[nodiscard]] bool make_mesh_field(std::span<const schema::Vec3> positions, std::span<const std::uint32_t> indices, DryField& out, std::string& error);

// The fields of the mesh and mask assets the volumes name, one per asset. A field code binds stays; one the binder brought lives
// while a world's index holds it.
struct DryAsset { std::uint64_t asset = 0; ExcluderShape shape = ExcluderShape::Mesh; bool outline = false; };
bool bind_dry_mesh(std::uint64_t asset, std::span<const schema::Vec3> positions, std::span<const std::uint32_t> indices);
bool bind_dry_mask(std::uint64_t asset, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> coverage);
bool bind_dry_field(std::uint64_t asset, DryField field, bool outline = false);
// Asked for the assets no field is bound for, all of an index at once; what it does not bind is not asked again until a binder is set
// or the asset is forgotten.
using DryBinder = std::function<void(std::span<const DryAsset>)>;
DryBinder set_dry_binder(DryBinder binder);    // the editor's; both return the one before
DryBinder set_dry_services(DryBinder binder);  // the scripting services', asked without the editor's; without both a world's own project is read
void forget_dry_asset(std::uint64_t asset);  // its file changed: every index reads it anew
// The field of an asset, brought by the binder when nothing holds it yet; null for one that does not read.
[[nodiscard]] std::shared_ptr<const DryField> dry_field(DryAsset asset);
// Binds from a project's asset database and returns how many it bound; an asset that does not read is an Error naming it.
std::size_t bind_dry_assets(assets::Database& db, std::span<const DryAsset> wanted);
std::size_t bind_dry_assets(const scene::Project& project, std::span<const DryAsset> wanted);

// A world's dry volumes at one moment. The renderer uploads `tree`, `list` and `records` as they are, so the shader (water_dry.slang)
// answers as contains() does.
class DryVolumes {
public:
    struct Volume {
        ecs::Entity entity;
        std::vector<std::uint64_t> above;    // the entities it hangs under
        schema::Vec3 lo{}, hi{};             // its box in the world
    };
    // rows of the matrix from positions (x and z less the origin) to 0 to 1 over the shape's box, then its field
    struct Record {
        float m[3][4] = {};
        std::uint32_t field = 0;             // the field's first row of 16 bytes plus one, 0 none
        std::uint32_t size_xy = 0, size_z = 0;  // cells along x and y (16 bits each) and z
        std::uint32_t shape = 0;
    };
    static constexpr std::uint32_t kNodeSide = 8, kNodeWords = kNodeSide * kNodeSide;
    static constexpr std::uint32_t kLeafVolumes = 4, kMaxDepth = 6;
    static constexpr std::uint32_t kMaxVolumes = 4096;
    static constexpr std::uint32_t kChild = 0x80000000u, kLast = 0x80000000u, kNone = 0xFFFFFFFFu;

    static constexpr std::uint32_t kAll = 0x100u, kOff = 0x200u;
    bool inland = false;
    [[nodiscard]] bool empty() const noexcept { return volumes.empty(); }
    // The point lies in a volume; `own`: the volumes of this entity and below it do not count.
    [[nodiscard]] bool contains(schema::Vec3 point, ecs::Entity own = {}) const noexcept;
    // No sea at the point: it lies in a volume, or over the sea level where the level does.
    [[nodiscard]] bool sea_dry(schema::Vec3 point, float level, ecs::Entity own = {}) const noexcept;
    // The first volume the point lies in, kNone without one.
    [[nodiscard]] std::uint32_t find(schema::Vec3 point, ecs::Entity own = {}, bool fresh = false) const noexcept;
    [[nodiscard]] bool excludes(schema::Vec3 point, float level, float surface, bool fresh, ecs::Entity own = {}) const noexcept;
    // The entity of the first volume that makes sea_dry true, invalid without one.
    [[nodiscard]] ecs::Entity volume_at(schema::Vec3 point, float level, ecs::Entity own = {}, bool fresh = false) const noexcept;

    std::vector<Volume> volumes;
    double origin_x = 0, origin_z = 0;
    float inv_side = 0;                      // one over the tree's side in metres
    std::vector<std::uint32_t> tree;         // nodes of 8 x 8 words: 0 empty, kChild | node, else its first entry in `list` plus one
    std::vector<std::uint32_t> list;         // record indices, kLast on a leaf's last
    std::vector<Record> records;             // as `volumes`
    std::vector<std::uint32_t> field_of;     // per record its field in `fields`
    std::vector<std::shared_ptr<const DryField>> fields;  // the distinct fields in the order of their rows
    std::uint32_t field_rows = 0;            // rows of 16 bytes all fields take
    std::uint64_t generation = 0, field_generation = 0;   // new with each change of the index, and of the set of fields
};
// The world's enabled volumes; null without one. Kept until a volume, its pose or a field changes; any thread.
[[nodiscard]] std::shared_ptr<const DryVolumes> dry_volumes(ecs::World& world);
[[nodiscard]] std::uint64_t dry_index_builds() noexcept;

// Ground below the sea as masks (manual 37, "Masks from the ground"): heights on a grid, row by row along +z, `spacing` metres apart.
struct GroundGrid {
    std::uint32_t width = 0, depth = 0;
    double x = 0, z = 0;                     // the first height's place in the world
    double spacing = 1;
    std::vector<float> heights;
};
struct BasinOptions {
    double level = 0;                        // the sea's
    double grow = 12;                        // m the mask reaches into the ground around a basin
    double min_area = 16;                    // m2: smaller hollows stay
    bool open = false;                       // a hollow that reaches the grid's edge counts as well
};
// One basin: ground below the level all around enclosed by ground above it, with its mask over a rectangle and its height range.
struct Basin {
    double min_x = 0, min_z = 0, max_x = 0, max_z = 0;
    float bottom = 0, top = 0;
    double area = 0, depth = 0;              // m2 below the level, m under it at the deepest
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> mask;          // the signed distance to the basin's border, 127.5 on it
};
[[nodiscard]] bool find_basins(const GroundGrid& ground, const BasinOptions& options, std::vector<Basin>& out, std::string& error);
// All basins of the grid in one mask over the whole grid; false without one.
[[nodiscard]] bool merge_basins(const GroundGrid& ground, const BasinOptions& options, Basin& out, std::string& error);

}  // namespace jage::water

JAGE_SCHEMA_TRAITS_NAMED(jage::water::WaterExcluder, "WaterExcluder");
JAGE_FP_STRICT_END
