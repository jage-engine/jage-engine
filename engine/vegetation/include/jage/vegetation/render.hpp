#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/mesh.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/json.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/vegetation/stage.hpp"
#include "jage/vegetation/vegetation.hpp"

namespace jage::renderer { class Renderer; }
namespace jage::assets { class Database; }
namespace jage::terrain { class TerrainRenderer; }

// The vegetation cells' renderer twin (manual 48, "Drawing"): the table baked into materials, arrays and keys, the ring around the
// camera grown and culled by the CPU stage, one count draw a class and page in every pass.
namespace jage::vegetation {

// A plant texture's import: its mips, its role and its colour space; a class array holds textures of one role and colour space.
struct PlantTexture {
    assets::MipSettings mips;
    assets::TextureRole role = assets::TextureRole::Color;
    bool srgb = true;
};
// What the table bake reads: a class's graph material (its JSON and graph, the folder its sub-graphs and 2D textures resolve
// below), a plant texture with its import settings, a 2D texture of a graph. A plant mesh is the renderer's bound mesh of its id.
struct PreparedTable;
struct BakeSources {
    std::function<bool(std::uint64_t material, core::json::Value& json, shadergraph::Graph& graph, std::string& reference, std::string& assets_dir, std::string& error)> material;
    std::function<bool(std::uint64_t texture, assets::Image& image, PlantTexture& import, std::string& error)> texture;
    std::function<bool(const std::string& reference, assets::Image& out)> image;
};
// A project's sources over its asset database: a material's JSON and graph below the assets folder, a texture with its import
// settings; every plant mesh not bound yet is bound from its model with the levels its plants draw.
[[nodiscard]] bool project_bake_sources(renderer::Renderer& r, assets::Database& db, const Table& table, BakeSources& out, std::string& error, const PreparedTable* prepared = nullptr);
// A plant mesh's primitive and the hash its levels derive by; false with the reason.
using PrimitiveLoader = std::function<bool(std::uint64_t mesh, assets::MeshPrimitive& primitive, core::Sha256& hash, std::string& error)>;
// Binds every plant mesh not bound yet with as many levels as its plants draw (up to 4, the engine's level chain); `derive` makes the
// chain from a primitive (the project's derivation cache), an empty one builds it.
using LevelDeriver = std::function<bool(const assets::MeshPrimitive& primitive, const core::Sha256& hash, const assets::MeshTarget& target, assets::MeshBlob& out, std::string& error)>;
// With Renderer::levels_beside a deriver may give the full level alone: the plant draws it until the others are added.
[[nodiscard]] bool bind_plant_meshes(renderer::Renderer& r, const Table& table, const PrimitiveLoader& load, const LevelDeriver& derive, std::string& error);
struct ClassBake {
    std::uint32_t material = 0;                         // MaterialStore index
    std::uint32_t layout = 0;                           // the one vertex layout of its keys' levels
    std::array<std::uint32_t, kClassArrays> arrays{};   // TextureStore index per array, 0 none
    bool contact = true;                                // its forward pass loads the contact shadows
    bool surface = true;                                // tint from the terrain sample, the layer mean without one
};
struct KeyBake { std::uint32_t mesh = 0, level = 0, plant = 0, class_row = 0, page = 0xFFFFFFFFu; };
struct TableBake {
    std::vector<ClassBake> classes;
    std::vector<KeyBake> keys;
};
// Every class's material and arrays and every key's mesh level into the renderer; refuses by name a texture or mesh that does not
// load, an array mixing roles or colour spaces, a mesh with fewer levels than its plant draws, and every limit of check_class_limits.

// What a table bake reads and encodes, made on any thread; the bake then only creates GPU objects.
struct PreparedTable {
    struct Array { std::vector<assets::TextureBlob> layers; };
    struct Class {
        core::json::Value json;
        shadergraph::Graph graph;
        std::string reference, assets_dir;
        std::array<Array, kClassArrays> arrays;
        std::map<std::string, assets::Image, std::less<>> images;  // the graph's own 2D textures, decoded
    };
    struct Mesh { assets::MeshPrimitive primitive; core::Sha256 hash{}; assets::MeshBlob levels; };
    std::vector<Class> classes;
    std::map<std::uint64_t, Mesh> meshes;  // by asset id
};
[[nodiscard]] bool prepare_table(const Table& table, const BakeSources& sources, PreparedTable& out, std::string& error);  // the classes

// The classes and meshes of a project's table, their derivations in the cache and their materials' too; `levels_beside` leaves a
// plant's levels the cache lacks to the bind.
[[nodiscard]] bool prepare_project_table(assets::Database& db, const Table& table, PreparedTable& out, std::string& error, bool levels_beside = false);
[[nodiscard]] bool bake_table(renderer::Renderer& r, const Table& table, const BakeSources& sources, std::string_view key, TableBake& out, std::string& error, const PreparedTable* prepared = nullptr);
// The same objects over the frames of a start: a job lays the class arrays out in upload buffers, a step on the thread that draws makes one plant
// mesh, one array or one class's material. The table, the database and what was prepared outlive it.
class TableStart {
public:
    TableStart(renderer::Renderer& r, assets::Database& db, const Table& table, const PreparedTable& prepared, std::string_view key = {});  // no key: one of its own
    ~TableStart();  // waits for the job; what nobody took goes
    TableStart(const TableStart&) = delete;
    TableStart& operator=(const TableStart&) = delete;
    enum class Step : std::uint8_t { Made, Waits, Done, Failed };  // Waits: the job still runs, nothing was made
    [[nodiscard]] Step step(std::string& error);
    // Parts until `slice_ns` are over (0: all of them, the job waited for); true once every one is made, false with `error` when one failed.
    [[nodiscard]] bool run(std::int64_t slice_ns, std::string& error);
    [[nodiscard]] bool laid_out() const noexcept;  // the job is over
    [[nodiscard]] TableBake take() noexcept;       // once Done, for VegetationRenderer::create
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
// The class limits the CPU table cannot check: 256 layers a class array, one vertex layout a class (`key_layouts` by key), and on a
// texture slots device 3 arrays a class (`slots`).
[[nodiscard]] bool check_class_limits(const Table& table, std::span<const std::uint32_t> key_layouts, bool slots, std::string& error);

struct RenderStats {
    std::uint64_t plan_builds = 0;  // since the table was baked
    std::uint32_t slots = 0, grown_slots = 0;           // chunk slots in use, of them grown on their terrain tile
    std::uint32_t occlusion_tested_blocks = 0, occluded_blocks = 0;
    std::uint64_t occluded_instances = 0;
    std::uint32_t blocks = 0, caster_blocks = 0;        // blocks culled for the camera, and those that cast within the caster reach
    std::uint32_t draws = 0, caster_draws = 0;          // camera draws, and the draws of the directional views that drew casters
    std::uint64_t instances = 0, casters = 0;           // instances in the camera list (the GPU stage's of its last frame read back), plants that cast
    std::vector<std::uint64_t> class_instances;         // per class, the camera list's
    std::vector<std::uint64_t> key_instances;           // per key, the same
    std::uint64_t grown_blocks = 0, frames = 0;
    bool gpu = false;                                   // the GPU stage grew and culled this frame
    bool dispatched = false;                            // the GPU stage dispatched its cull: the eye, blocks, cells or levers changed
    std::uint32_t frame_grown = 0, frame_pages = 0;     // blocks grown and cell pages uploaded this frame
    std::uint32_t waiting_blocks = 0;                   // blocks in reach not grown yet (the GPU stage grows 8 a frame, nearest first)
    std::uint64_t frame_bytes = 0, pages_uploaded = 0, bytes_uploaded = 0;
    double collect_ms = 0, grow_ms = 0, cull_ms = 0;    // this frame's CPU time: the whole collect, the CPU stage's grow, the cull (the GPU stage's pass words)
};
// The stage that grows and culls: Auto follows vegetation.stage (RenderSettings::vegetation_stage), whose auto is the GPU stage where the
// device's compute writes buffers that draws read, else the CPU stage.
enum class StageMode : std::uint8_t { Auto, Cpu, Gpu };
// The casters one directional view drew, by key at the mesh levels its own texels need: its index in Renderer::shadow_views(), its light's level,
// its layer (ShadowView::layer) and whether it is a strip or a rect of the level.
struct CasterList {
    std::uint32_t view = 0, level = 0, layer = 0;
    bool strip = false;
    Lists plants;
};
// A frame's lists and draw records as the stage left them: per key the counts and offsets, the instances, then the camera list's
// DrawCountRecords and their DrawCountRanges as 32-bit words. The casters' lists are the CPU's on both stages, one a view that drew.
struct StageLists {
    Lists camera;
    std::vector<CasterList> casters;
    std::vector<std::uint32_t> draw_words;
    std::vector<std::uint32_t> camera_bends;  // of the GPU stage in a gusty wind, a word a listed plant (manual 48)
};

// One level of a plant as the last frame drew it: `from` metres on, by its row or by its greatest height on screen, the reach when that lies past it.
struct DrawnLevel { std::uint64_t mesh = 0; std::uint32_t triangles = 0; float from = 0; std::uint32_t share = 1; std::uint64_t places = 0; };

// Cells of a resident chunk whose cover does not grow on the world layer under them, one entry a chunk, type and layer.
struct SuppressedCells { std::int32_t x = 0, z = 0; std::uint32_t type = 0, layer = 0, cells = 0; };

namespace scene_detail { struct BlockControl; }
class VegetationRenderer {
public:
    // The world's table baked, the cells grown on `near`'s tiles; the chunks' cells arrive by admit (a client package's section 7 or a file).
    [[nodiscard]] static std::unique_ptr<VegetationRenderer> create(renderer::Renderer& r, terrain::TerrainRenderer& tiles, const scene::WorldGrid& grid, Table table, const BakeSources& sources, std::string& error, const PreparedTable* prepared = nullptr);
    // Over a table baked already, by TableStart; its materials and arrays go with the vegetation renderer.
    [[nodiscard]] static std::unique_ptr<VegetationRenderer> create(renderer::Renderer& r, terrain::TerrainRenderer& tiles, const scene::WorldGrid& grid, Table table, TableBake bake, std::string& error);
    ~VegetationRenderer();
    VegetationRenderer(const VegetationRenderer&) = delete;
    VegetationRenderer& operator=(const VegetationRenderer&) = delete;
    [[nodiscard]] bool admit(std::int32_t x, std::int32_t z, std::span<const std::uint8_t> stream, std::string& error);
    void evict(std::int32_t x, std::int32_t z);
    // A rect of a resident chunk's cells (row-major rect.w * rect.h), checked; a change lives while the chunk streams.
    [[nodiscard]] bool set_cells(std::int32_t x, std::int32_t z, CellRect rect, std::span<const std::uint32_t> cells, std::string& error);
    [[nodiscard]] bool get_cells(std::int32_t x, std::int32_t z, CellRect rect, std::vector<std::uint32_t>& out, std::string& error) const;
    // The vegetation renderer that draws through `r` (the one its vegetation source is), null when none does.
    [[nodiscard]] static VegetationRenderer* of(const renderer::Renderer& r) noexcept;
    // Over the frame's quality keys (vegetation.cells, .shadows, .stage; .reach and .density come from the settings alone):
    void set_drawn(bool on) noexcept;         // off: the renderer gets no draw, whatever vegetation.cells says
    void set_casters(bool on) noexcept;       // off: no casters, whatever vegetation.shadows says
    void set_stage(StageMode mode) noexcept;  // Cpu or Gpu stands over vegetation.stage, Auto follows it; a change of stage grows every block again
    void set_upload_budget(std::uint64_t bytes) noexcept;  // cell pages a frame, 8 MiB
    // The last frame's lists and records (the GPU stage's read back after the device finished); false with the reason.
    [[nodiscard]] bool read_lists(StageLists& out, std::string& error);
    [[nodiscard]] const RenderStats& stats() const noexcept;
    [[nodiscard]] const VegetationTable& cover_table() const noexcept;
    [[nodiscard]] std::vector<DrawnLevel> levels(std::size_t plant) const;  // empty for a row the table has not
    [[nodiscard]] const Resident& resident() const noexcept;
    [[nodiscard]] const TableBake& bake() const noexcept;
    [[nodiscard]] const Lists& camera_lists() const noexcept;  // the last frame's
    [[nodiscard]] const std::vector<CasterList>& caster_lists() const noexcept;
    // Over the chunks of the ring whose tiles are in, in chunk, type and layer order (cells that grow nothing are left out).
    [[nodiscard]] std::vector<SuppressedCells> suppressed() const;
    struct Impl;
private:
    friend struct scene_detail::BlockControl;
    explicit VegetationRenderer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::vegetation
