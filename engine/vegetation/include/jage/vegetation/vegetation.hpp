#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/scene/document.hpp"
#include "jage/schema/schema.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::scene { class Project; }

// Vegetation cells (manual 48): four bytes per terrain quad, the cover table they index, the chunks around the camera.
namespace jage::vegetation {

// chunks/<key>/vegetation.cells: magic, u32 version, u32 quads per axis, u32 zero, then the raw deflate of quads^2 u32 at z * quads + x.
inline constexpr char kCellsMagic[8] = {'J', 'A', 'G', 'E', 'V', 'E', 'G', 'C'};
inline constexpr std::uint32_t kCellsVersion = 1;
inline constexpr std::uint32_t kCellsHead = 20;
inline constexpr std::string_view kCellsFile = "vegetation.cells";  // scene::kVegetationCellsFile
inline constexpr std::uint32_t kMaxQuads = 512;  // a place's position is 16 bits at 1/128 quad
inline constexpr std::uint8_t kStillBit = 1;  // byte 3 bit 0: no wind; bits 1 to 7 are zero

struct Cell {
    std::uint8_t type = 0;     // the cover's row, 0 none
    std::uint8_t density = 0;  // share d / 255 of the cover's places that hold a plant
    std::uint8_t growth = 0;   // g / 255 of the plant's drawn height, 0 draws nothing
    std::uint8_t bits = 0;     // kStillBit
    [[nodiscard]] bool operator==(const Cell&) const = default;
};
[[nodiscard]] constexpr std::uint32_t cell_word(Cell c) noexcept { return std::uint32_t{c.type} | std::uint32_t{c.density} << 8 | std::uint32_t{c.growth} << 16 | std::uint32_t{c.bits} << 24; }
[[nodiscard]] constexpr Cell cell_of(std::uint32_t w) noexcept {
    return Cell{static_cast<std::uint8_t>(w), static_cast<std::uint8_t>(w >> 8), static_cast<std::uint8_t>(w >> 16), static_cast<std::uint8_t>(w >> 24)};
}

// The raw deflate of the words (fixed Huffman, deterministic), as the file and the client package's section 7 hold it.
[[nodiscard]] std::vector<std::uint8_t> deflate_cells(std::span<const std::uint32_t> cells);
// `covers` 0 skips the type check; every refusal names the cell, its x and z, and the field.
[[nodiscard]] bool check_cell_words(std::span<const std::uint32_t> cells, std::uint32_t quads, std::uint32_t covers, std::string& error);
[[nodiscard]] bool inflate_cells(std::span<const std::uint8_t> stream, std::uint32_t quads, std::uint32_t covers, std::vector<std::uint32_t>& cells, std::string& error);
[[nodiscard]] std::vector<std::uint8_t> cells_bytes(std::uint32_t quads, std::span<const std::uint32_t> cells);
// `quads` 0 takes the head's; `stream` points at the deflate inside `bytes`.
[[nodiscard]] bool check_cells_head(std::span<const std::uint8_t> bytes, std::uint32_t& quads, std::span<const std::uint8_t>& stream, std::string& error);
[[nodiscard]] bool check_cells(std::span<const std::uint8_t> bytes, std::uint32_t quads, std::uint32_t covers, std::vector<std::uint32_t>& cells, std::string& error);

// The cover table, vegetation/<name>.vegtable.json below the world (schema structs, the inspector's fields).
struct VegetationMaterialTag { static constexpr std::string_view name = "material"; };
struct VegetationMeshTag { static constexpr std::string_view name = "mesh"; };
struct VegetationTextureTag { static constexpr std::string_view name = "texture"; };
enum class VegetationTint : std::uint8_t { Surface = 0, LayerMean = 1 };
enum class VegetationContactShadows : std::uint8_t { Auto = 0, On = 1, Off = 2 };

inline constexpr std::uint32_t kMaxCovers = 255, kMaxPlants = 1023, kMaxKeys = 128, kMaxLayers = 256, kMaxPlaces = 16;
// where a level with a mesh of its own follows by itself: the one before it draws fewer pixels a triangle at 1080 lines, its plant filling half its height squared
inline constexpr float kTrianglePixels = 4, kPlantFill = 0.5f;
inline constexpr std::uint32_t kCoverPlants = 7, kMaxLevels = 4, kClassArrays = 4, kGraphValues = 8;

struct VegetationClass {
    schema::AssetRef<VegetationMaterialTag> material{};  // a graph material of the vegetation domain
    schema::StringId arrays[kClassArrays]{};            // the graph's texture-array properties; an empty name ends the list
    std::uint32_t array_texels = 512;                   // the side of each array's layers
    VegetationTint tint = VegetationTint::Surface;
    VegetationContactShadows contact_shadows = VegetationContactShadows::Auto;
};
// A level with a mesh of its own, which may stand for several places: a clump card with share 8 for eight tufts.
struct VegetationPlantLevel {
    schema::AssetRef<VegetationMeshTag> mesh{};
    float from = 0;                                      // metres at which it follows the level before, 0: where that one's triangles fall under kTrianglePixels
    std::uint16_t share = 1;                             // one of this many places, by rank
    [[nodiscard]] bool empty() const noexcept { return mesh.id == 0; }
};
struct VegetationPlant {
    schema::StringId name{};
    std::uint16_t class_row = 0;                             // the class it draws in
    schema::AssetRef<VegetationMeshTag> mesh{};
    std::uint8_t levels = 1;                             // the mesh's first 1 to 4 levels
    float min_height = 0.3f, max_height = 0.6f;          // metres at growth 255, the hashed size between them
    float mesh_height = 1;                               // the mesh's own height, which the drawn height scales
    float sink = 0;                                      // metres below the ground
    float full = 20, reach = 70, fade = 20, far_share = 0.3f;  // full density to `full`, drawn to `reach`, the last `fade` metres shrink to none, `far_share` kept where they start
    float wind = 1;                                      // sway strength
    float caster_reach = 0;                              // metres to which it casts sun shadows, 0 none
    float variation = 0.08f;                             // the graph's Value is 1 plus or minus this
    float lean = 0;                                      // 0 upright, its foot on the slope; 1 leans down the slope by its height, its foot level
    schema::AssetRef<VegetationTextureTag> textures[kClassArrays]{};  // one layer per class array
    float values[kGraphValues]{};                        // the graph's eight plant values
    float sway_period = 0;                               // seconds of its own swing in the gusts, 0 from its height (manual 48, "Wind")
    VegetationPlantLevel own_levels[kMaxLevels - 1]{};   // the levels after `mesh`, an empty entry ends the list, none: `levels` counts
};
inline constexpr std::uint32_t kLayerMaskWords = 8;     // 255 world layers, a bit each
struct VegetationCover {
    std::uint8_t places = 1;                             // places per cell, 1 to 16
    std::uint16_t plants[kCoverPlants]{};                // plant rows; a share of 0 ends the list
    float shares[kCoverPlants]{};                        // their shares of the places, summing to 1 at most
    std::uint32_t layers[kLayerMaskWords]{};             // the world layers it grows on, layer i at bit i % 32 of word i / 32; all 0: every layer
};
struct VegetationTable {
    float wavelength = 6;                                // metres of the wind's wave
    float gust_share = 0.35f;                            // the gust's share of the sway
    schema::Buffer<VegetationClass, 2> classes;
    schema::Buffer<VegetationPlant, 1> plants;
    schema::Buffer<VegetationCover, 2> covers;           // row 0 is no cover: cell type t reads covers[t - 1]
};

// The table as the stages read it: covers with cumulative u16 shares, plants with their first key, layers per class array.
struct CompiledCover { std::uint8_t places = 0, count = 0; std::uint16_t plant[kCoverPlants]{}, cumulative[kCoverPlants]{}; std::uint32_t layers[kLayerMaskWords]{}; };  // layers: every bit for a cover without a mask
struct CompiledPlant { std::uint16_t first_key = 0, class_row = 0; std::uint8_t levels = 1; std::uint16_t layer[kClassArrays]{}; bool own = false; };
struct KeyMesh { std::uint64_t mesh = 0; std::uint32_t level = 0; };  // the mesh a key draws and the step of its chain, 0 for a level with a mesh of its own
struct Table {
    VegetationTable source;
    std::vector<CompiledCover> covers;
    std::vector<CompiledPlant> plants;
    std::vector<std::vector<std::uint64_t>> layers;   // per class * kClassArrays + array: the textures in layer order
    std::vector<KeyMesh> key_meshes;                  // per key
    std::uint32_t keys = 0, max_places = 0;
    float greatest_reach = 0;
    core::Sha256 digest{};                            // of the canonical JSON
};
// Whether cell type `type` (cover row type - 1) grows on world layer `layer`; type 0 and the hole mark 255 never.
[[nodiscard]] bool cover_grows_on(const Table& table, std::uint32_t type, std::uint32_t layer) noexcept;
// Checks every limit by name: 255 covers, 1023 plants, 128 keys, 256 layers a class array, 16 places, 7 plants a cover, a reach of
// 15/16 of `chunk_side` metres (0 skips it); the one vertex layout a class is the render twin's check, it knows the meshes.
[[nodiscard]] bool compile_table(const VegetationTable& source, double chunk_side, Table& out, std::string& error);
// Every mesh the table draws, each once in key order.
[[nodiscard]] std::vector<std::uint64_t> drawn_meshes(const Table& table);
// The levels a plant mesh's chain is derived with: the most of the table's plants that draw it, 0 for a mesh none draws.
[[nodiscard]] std::uint32_t mesh_levels(const Table& table, std::uint64_t mesh) noexcept;
[[nodiscard]] bool table_from_json(const core::json::Value& v, VegetationTable& out, std::string& error);
// A plant without levels of its own is written without `own_levels`; `whole` names every field, for an editor.
[[nodiscard]] core::json::Value table_to_json(const VegetationTable& t, bool whole = false);
// The world's table (scene.json's vegetation block) read below the world folder and compiled; false with the reason, `present` false without a block.
[[nodiscard]] bool load_world_table(const scene::Project& project, const scene::Document& world, std::string_view world_dir, Table& out, bool& present, std::string& error);

// A world of the project with its table and its cells' quads per axis (the terrain block's samples - 1).
struct WorldCells {
    std::string name, dir, table_file;  // the table's full path
    scene::WorldGrid grid;
    std::uint32_t count_x = 0, count_z = 0, quads = 0;
    bool table_present = false;
    Table table;
};
[[nodiscard]] bool open_world(const scene::Project& project, std::string_view world, WorldCells& out, std::string& error);
// The same from the world's document as it is already held: only its table is read.
[[nodiscard]] bool open_world(const scene::Project& project, std::string_view world, const scene::Document& doc, WorldCells& out, std::string& error);
// A grid chunk's vegetation.cells at z * quads + x; `present` false and every cell 0 without the file.
[[nodiscard]] bool read_chunk(const scene::Project& project, const WorldCells& world, std::uint32_t x, std::uint32_t z, std::vector<std::uint32_t>& cells, bool& present, std::string& error);
[[nodiscard]] bool write_chunk(const scene::Project& project, const WorldCells& world, std::uint32_t x, std::uint32_t z, std::span<const std::uint32_t> cells, std::string& error);
struct ValidateReport {
    std::uint32_t chunks = 0, with_cells = 0;
    std::uint64_t cells = 0, covered = 0, still = 0;
    std::vector<std::uint64_t> per_cover;            // cells per type, index 0 none
    std::vector<std::string> errors;                 // each names its chunk
    [[nodiscard]] bool ok() const noexcept { return errors.empty(); }
};
// The table and every chunk's cells file against it and the terrain.
[[nodiscard]] bool validate_cells(const scene::Project& project, std::string_view world, ValidateReport& out, std::string& error);
// Raw cell grids `folder/<key><ext>` (quads^2 little-endian u32 at z * quads + x) into every grid chunk's vegetation.cells.
struct ImportReport { std::uint32_t grids = 0, absent = 0; std::uint64_t bytes = 0; };
[[nodiscard]] bool import_cells(const scene::Project& project, std::string_view world, std::string_view folder, std::string_view ext, ImportReport& out, std::string& error);
// Plants survey.trees points from chunks/<key>/survey.trees into vegetation.cells (manual 42, 48).
struct SurveyPlantOptions {
    std::uint8_t cover_type = 1;
    float min_confidence = 0.35f;
    float min_height = 2.0f;
    float max_height = 40.0f;
    bool clear_existing = false;
};
struct SurveyPlantReport {
    std::uint32_t chunks_written = 0;
    std::uint64_t trees_read = 0;
    std::uint64_t trees_planted = 0;
    std::uint64_t cells_covered = 0;
};
[[nodiscard]] bool plant_survey_trees(const scene::Project& project, std::string_view world, const SurveyPlantOptions& options, SurveyPlantReport& out, std::string& error);

// `jage vegetation render` and `bench` live in the renderer twin, which sets the command at static initialisation; the server has none.
using RenderCommand = int (*)(std::span<const std::string_view> args);
void set_render_command(RenderCommand command) noexcept;

// A chunk's cells in the order the GPU pages hold them: blocks of 16 x 16 cells, a block one 1 KiB page, blocks row by row.
inline constexpr std::uint32_t kBlockSide = 16, kBlockCells = 256, kPageBytes = 1024;
[[nodiscard]] constexpr std::uint32_t blocks_per_axis(std::uint32_t quads) noexcept { return (quads + kBlockSide - 1) / kBlockSide; }
[[nodiscard]] constexpr std::uint32_t paged_index(std::uint32_t quads, std::uint32_t x, std::uint32_t z) noexcept {
    return ((z / kBlockSide) * blocks_per_axis(quads) + x / kBlockSide) * kBlockCells + (z % kBlockSide) * kBlockSide + x % kBlockSide;
}

struct CellRect { std::uint32_t x = 0, z = 0, w = 0, h = 0; };

// Each camera keeps nine slots in page order. All windows use the same streamed chunks.
inline constexpr std::uint32_t kSlots = 9;
struct Slot {
    bool used = false;
    std::int32_t x = 0, z = 0;
    std::vector<std::uint32_t> cells;     // blocks_per_axis^2 * 256 in page order
    std::vector<std::uint64_t> dirty;     // a bit a page
    bool edited = false;
    std::uint64_t generation = 0;         // bumped when the slot takes another chunk
};
class Resident {
public:
    void configure(std::uint32_t quads, std::uint32_t count_x, std::uint32_t count_z, std::uint32_t covers);
    [[nodiscard]] std::uint32_t quads() const noexcept { return quads_; }
    [[nodiscard]] std::uint32_t pages() const noexcept { return blocks_per_axis(quads_) * blocks_per_axis(quads_); }
    // A streamed chunk's deflate (file or section 7), checked; replaces what it held.
    [[nodiscard]] bool admit(std::int32_t x, std::int32_t z, std::span<const std::uint8_t> stream, std::string& error);
    void evict(std::int32_t x, std::int32_t z);
    [[nodiscard]] bool streamed(std::int32_t x, std::int32_t z) const noexcept;
    // Select a camera's ring for centre, slot, slot_of and take_dirty. The first ring is zero.
    void select_window(std::size_t index);
    void release_window(std::size_t index);
    // The ring around chunk (cx, cz): a chunk that stays keeps its slot; false only when a kept deflate no longer inflates.
    [[nodiscard]] bool centre(std::int32_t cx, std::int32_t cz, std::string& error);
    [[nodiscard]] int slot_of(std::int32_t x, std::int32_t z) const noexcept;
    [[nodiscard]] const Slot& slot(std::uint32_t i) const noexcept JAGE_LIFETIMEBOUND { return windows_[current_][i]; }
    // Writes a rect of a streamed chunk (row-major cells of rect.w * rect.h), checked against the table's covers.
    [[nodiscard]] bool set_cells(std::int32_t x, std::int32_t z, CellRect rect, std::span<const std::uint32_t> cells, std::string& error);
    [[nodiscard]] bool get_cells(std::int32_t x, std::int32_t z, CellRect rect, std::vector<std::uint32_t>& out, std::string& error) const;
    // The marked pages of slot i, in ascending order, cleared.
    void take_dirty(std::uint32_t i, std::vector<std::uint32_t>& pages);
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] std::size_t streamed_count() const noexcept { return stored_.size(); }
private:
    [[nodiscard]] static std::uint64_t key(std::int32_t x, std::int32_t z) noexcept { return static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32 | static_cast<std::uint32_t>(z); }
    [[nodiscard]] bool fill(Slot& s, std::int32_t x, std::int32_t z, std::string& error);
    void assign(Slot& s, std::int32_t x, std::int32_t z, std::span<const std::uint32_t> flat);
    void mark_all(Slot& s);
    [[nodiscard]] const Slot* find(std::int32_t x, std::int32_t z) const noexcept;
    void release(Slot& s);
    std::uint32_t quads_ = 0, count_x_ = 0, count_z_ = 0, covers_ = 0;
    std::map<std::uint64_t, std::vector<std::uint8_t>> stored_;
    using Window = std::array<Slot, kSlots>;
    std::vector<Window> windows_{1};
    std::size_t current_ = 0;
    std::uint64_t generation_ = 0;
};

}  // namespace jage::vegetation

JAGE_SCHEMA_TRAITS_NAMED(jage::vegetation::VegetationClass, "VegetationClass");
JAGE_SCHEMA_TRAITS_NAMED(jage::vegetation::VegetationPlantLevel, "VegetationPlantLevel");
JAGE_SCHEMA_TRAITS_NAMED(jage::vegetation::VegetationPlant, "VegetationPlant");
JAGE_SCHEMA_TRAITS_NAMED(jage::vegetation::VegetationCover, "VegetationCover");
JAGE_SCHEMA_TRAITS_NAMED(jage::vegetation::VegetationTable, "VegetationTable");

JAGE_FP_STRICT_END
