#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/sha256.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/schema/types.hpp"
#include "jage/terrain/terrain.hpp"

namespace jage::assets { class DerivationCache; }
namespace jage::renderer { class Renderer; struct RenderSettings; struct ProceduralView; }
namespace jage::rhi { class Device; class CommandList; }

// The terrain renderer (manual 15, "Terrain"; manual 42, "Drawing" and "Material"): CDLOD over a slot pool with an apron, exact border
// positions, the morph, per-pixel normals, casters at the main camera's level, the layer material; not in the server profile.
namespace jage::platform { class ResolvedRoot; }

namespace jage::terrain {

inline constexpr std::uint32_t kPatchQuads = 8;      // quads per node edge; a node of level L spans 8 * 2^L samples
inline constexpr std::uint32_t kMaxLevels = 7;       // 1 to 64 samples between vertices
inline constexpr std::uint32_t kHeaderWords = 40;    // the draw buffer's frame header (terrain_cdlod.slang, TerrainFrame)
inline constexpr std::uint32_t kNodeWords = 4;       // a node: slot, level and quadrant mask; the chunk's first global sample; its corner
inline constexpr std::uint32_t kMorphWord = 18;      // the header's morph start and 1 / length per level
inline constexpr float kMorphShare = 0.3f;           // the share of a level's ring over which it morphs into the next
inline constexpr float kMorphMargin = 0.99f;         // the morph ends this share inside the range: the border vertex is fully morphed
inline constexpr float kLayerWrap = 1024;            // a layer repeats a whole number of times in this many metres (the render origin's grid)

// The levels a world's tiles hold: (samples - 1) / kPatchQuads must be a power of two; the chunk's coarsest level is its log2, at most 6.
[[nodiscard]] bool tile_levels(std::uint32_t samples, std::uint32_t& levels, std::string& error);

[[nodiscard]] std::atomic<std::uint64_t>& render_tile_bytes() noexcept;  // the memory pool "terrain-tiles"
// A resident chunk's render data, baked on the CPU from its heights and its eight neighbours' (the apron).
struct RenderTile {
    std::uint32_t cx = 0, cz = 0, samples = 0, levels = 0;
    std::vector<std::uint16_t> codes;          // (samples + 2)^2 world codes; row z + 1, column x + 1 hold sample (x, z)
    std::vector<float> lo, hi;                 // per node and level (level_first[L] + z * n + x), heights of its samples
    std::array<std::uint32_t, kMaxLevels> level_first{};
    std::vector<std::uint8_t> surface;         // (samples + 1)^2 world layer indices, kCutQuad where cut; row z + 1, column x + 1 hold quad (x, z)
    std::vector<std::uint16_t> blend;          // the second layers of the same quads (surface_blend), empty: none
    std::vector<std::uint8_t> node_cut;        // per node and level as lo and hi: 1 when the node holds a cut quad of its own tile
    std::uint32_t cut_quads = 0;
    std::uint64_t ground_revision = 0;
    core::MemoryShare held = core::MemoryShare(render_tile_bytes());
    void count() noexcept { held.set(core::held_bytes(codes) + core::held_bytes(lo) + core::held_bytes(hi) + core::held_bytes(surface) + core::held_bytes(node_cut)); }
    [[nodiscard]] std::uint16_t code(int x, int z) const noexcept { return codes[static_cast<std::size_t>(z + 1) * (samples + 2) + static_cast<std::size_t>(x + 1)]; }
    [[nodiscard]] std::uint8_t quad(int x, int z) const noexcept { return surface[static_cast<std::size_t>(z + 1) * (samples + 1) + static_cast<std::size_t>(x + 1)]; }
    [[nodiscard]] std::uint32_t nodes(std::uint32_t level) const noexcept { return (samples - 1) / (kPatchQuads << level); }
};
// Neighbour order: -x, +x, -z, +z, then the corners (-x -z), (+x -z), (-x +z), (+x +z); an empty span is the world's edge, which
// repeats the tile's own edge sample.
using Neighbours = std::array<std::span<const float>, 8>;
[[nodiscard]] bool bake_tile(const scene::WorldTerrain& t, std::uint32_t cx, std::uint32_t cz, std::span<const float> heights, const Neighbours& neighbours, RenderTile& out, std::string& error);
// The surface map (surface_quads: paint, empty layer 0, and cut quads, quads^2 bytes each as the files hold them) and the nodes' cut
// flags, into a tile bake_tile made.
[[nodiscard]] bool bake_surface(const TileSurface& own, const SurfaceNeighbours& neighbours, RenderTile& out, std::string& error);
// A tile from codes with an apron of `apron` samples ((samples + 2 apron)^2, a client package's or the far file's) and its surface map.
[[nodiscard]] bool tile_from_codes(const scene::WorldTerrain& t, std::uint32_t cx, std::uint32_t cz, std::span<const std::uint16_t> codes, std::uint32_t apron, std::span<const std::uint8_t> quads,
                                   RenderTile& out, std::string& error, std::span<const std::uint16_t> blend = {});
// Samples of a tile with its inner apron ring, from -1 to samples, both ends of the range included.
struct TileRect { std::int32_t x0 = 0, z0 = 0, x1 = -1, z1 = -1; };
// The codes inside `rect` taken over into a tile tile_from_codes made, and the node heights over them.
void update_tile_codes(const scene::WorldTerrain& t, const TileRect& rect, std::span<const std::uint16_t> codes, std::uint32_t apron, RenderTile& tile) noexcept;
// The surface map inside `rect` (quads, the ring at -1 and samples - 1 included) taken over from a whole map, with the cut flags of the nodes.
void update_tile_surface(const TileRect& rect, std::span<const std::uint8_t> quads, RenderTile& tile, std::span<const std::uint16_t> blend = {}) noexcept;
[[nodiscard]] std::uint64_t tile_upload_bytes(std::uint32_t samples) noexcept;  // one slot's heights and layers, what an upload budget counts

// The CPU model of the shader's sample normal (terrain_sample_normal): code differences times the quantum, y twice the spacing, unnormalised.
[[nodiscard]] schema::Vec3 sample_normal(const RenderTile& tile, float quantum, float spacing, int x, int z) noexcept;

// Ranges per level: the finest reaches `lod_distance`, each next twice as far; the morph runs over the last kMorphShare of each ring.
struct LodRanges {
    std::uint32_t levels = 0;
    bool lod = true;                           // false: every chunk whole at its coarsest level, no morph
    std::array<float, kMaxLevels> range{}, morph_start{}, morph_end{};
};
// `morph_top`: the coarsest level morphs into the next as well (a far terrain continues it)
// `below`: a finer level continues in another renderer, so level 0 morphs over the band of the level under it
[[nodiscard]] LodRanges lod_ranges(float lod_distance, std::uint32_t levels, bool lod, bool morph_top = false, bool below = false);

// A selected node: the slot's tile, its level, the quadrants it draws (the others drawn finer), its box relative to the render origin.
struct TerrainNode {
    std::uint32_t slot = 0, level = 0, mask = 0xF;
    bool cut = false;                          // holds a cut quad: drawn by the holes variant
    std::int32_t chunk_x = 0, chunk_z = 0;     // the chunk's first global sample: cx * (samples - 1)
    std::uint32_t local_x = 0, local_z = 0;    // the node's corner in the chunk's samples
    schema::Vec3 lo{}, hi{};
};
// Where the world's samples sit relative to the render origin: positions are float(global sample - origin) * spacing + offset.
struct SampleFrame {
    std::int32_t origin_x = 0, origin_z = 0;
    float offset_x = 0, offset_z = 0, base = 0, spacing = 1, quantum = 1;
    float height_shift = 0;                    // minus the render origin's height
};
[[nodiscard]] SampleFrame sample_frame(const scene::WorldTerrain& t, const scene::WorldGrid& g, const schema::Vec3& render_origin);
[[nodiscard]] SampleFrame sample_frame_world(const scene::WorldTerrain& t, const scene::WorldGrid& g, const core::Vec3d& world_origin);
// The far terrain's view of the near one (manual 42, "Streaming"): which near chunks draw, so the far nodes over them are skipped.
struct FarCover {
    const std::vector<std::uint8_t>* drawn = nullptr;  // per near grid chunk, z * count_x + x: 1 when its tile is resident
    std::uint32_t count_x = 0, count_z = 0;
    std::uint32_t chunk_samples = 0;                    // far samples per near chunk
    float finer = 0;                                    // the near range of the level below the far's finest: a node in it is clamped
};
// CDLOD selection over the resident tiles (slot = index in `tiles`, null skipped) from `camera` (relative to the render origin); every
// node of the LOD structure, unculled: the camera draw culls them by its frustum, each shadow view by its own (main camera's level).
void select_nodes(std::span<const RenderTile* const> tiles, const SampleFrame& frame, const LodRanges& ranges, const schema::Vec3& camera, std::vector<TerrainNode>& out, const FarCover* cover = nullptr,
                  std::uint32_t* clamped = nullptr);

// Every node of one level, whole (the crack check's uniform views: one level cannot crack).
void select_uniform(std::span<const RenderTile* const> tiles, const SampleFrame& frame, std::uint32_t level, std::vector<TerrainNode>& out);
// The drawn node of `slot` holding the point (x, z) relative to the render origin, or null.
[[nodiscard]] const TerrainNode* node_at(std::span<const TerrainNode> nodes, std::uint32_t slot, float x, float z) noexcept;

// The vertex transform of terrain_cdlod.slang on the CPU: node vertex (i, j) of quadrant `q` relative to the render origin,
// morphed by its distance from `camera`; `steps`: the levels its morph chain runs through.
[[nodiscard]] schema::Vec3 vertex_position(const RenderTile& tile, const TerrainNode& node, const SampleFrame& frame, const LodRanges& ranges, const schema::Vec3& camera, std::uint32_t i, std::uint32_t j,
                                           std::uint32_t* steps = nullptr);

// A world layer's albedo (sRGB unless albedo_srgb is false), tangent-space normal (x along +u, y toward the top row) and mask map
// (R metallic, G occlusion, B height, A smoothness), repeating every |tile| metres; negative tile_z puts the top row toward +z.
struct TerrainLayer {
    assets::Image albedo, normal, mask;
    // or decoded where the arrays are built: the files, the albedo's size and mean colour (linear or stored-byte by albedo_srgb)
    std::string albedo_file, normal_file, mask_file;
    std::uint32_t albedo_size = 0;
    std::array<float, 4> mean{};
    float mean_alpha = 1.0f;
    bool has_mean = false;
    std::array<float, 4> mask_mean{};  // the mask's mean, stored bytes / 255; valid with has_mask_mean
    bool has_mask_mean = false;
    float tile_x = 4, tile_z = 4;
    float smoothness = 0.1f, metallic = 0, normal_scale = 1;
    bool specular_off = false;
    bool stochastic = true;  // with the material's stochastic sampling on: this layer reads through the cells
    float depth = 0;         // metres between the mask map's lowest and highest height (blue): the ground's relief near the camera, 0 none
    float level = -1;        // the mask height that lies on the terrain's own surface, 0 to 1; under 0 the mask's mean
};
// The layer arrays' encoding: BC7 (BC7Srgb or BC7Unorm) and BC5 (normals), BC1 (sRGB only) and BC5, or uncompressed RGBA8.
enum class LayerCompression : std::uint8_t { BC7, BC1, None };
inline constexpr float kMaxLayerDepth = 1.0f;  // metres
inline constexpr std::string_view kTerrainLayersFile = "terrain.layers.json";
inline constexpr std::int64_t kTerrainLayersFormat = 1;

// Pre-derived streamed-world layer arrays and colour map (manual 42, "Material"), loaded without decoding or mip building.
struct PrebakedTerrainLayerMeta {
    std::uint32_t world_index = 0;
    float tile_x = 4, tile_z = 4;
    float smoothness = 0.1f, metallic = 0, normal_scale = 1;
    std::array<float, 4> mean{0.18f, 0.18f, 0.18f, 0.1f};
    float mean_alpha = 1.0f;
    bool specular_off = false;
    bool stochastic = true;
    bool has_mask = false;                     // a slice of `mask` holds its mask map, in the order of the layers that have one
    std::array<float, 4> mask_mean{};
    float depth = 0, level = -1;               // TerrainLayer::depth and level
};
struct PrebakedTerrainLayers {
    bool valid = false;
    std::uint32_t size = 0;
    std::vector<std::uint8_t> remap;
    std::array<std::uint8_t, 256> layer_present{};
    std::vector<PrebakedTerrainLayerMeta> layers;
    renderer::StochasticSettings stochastic;
    std::vector<assets::TextureBlob> albedo;
    std::vector<assets::TextureBlob> normal;
    std::vector<assets::TextureBlob> mask;     // the layers with a mask map, in layer order
    float height_blend = 0;
    assets::TextureBlob colour_map;
    bool has_colour_map = false;
    bool albedo_srgb = true;
    bool colour_map_srgb = true;
    bool colour_map_source = false;
    std::string surface_material;
};
// The terrain material: the world layer table's layers by index (manual 42, "Material"), the colour map at distance, or, without
// layers, one colour with an optional RGBA8 image repeating every `tile` metres.
namespace detail { struct EncodedTerrainMaterial; struct StagedTerrainMaterial; }
struct TerrainMaterial {
    schema::Color color{0.42f, 0.46f, 0.34f, 1};
    float smoothness = 0.15f;
    bool specular_off = false;
    std::uint32_t image_width = 0, image_height = 0;
    std::vector<std::uint8_t> image_rgba;
    float tile = 4;
    std::vector<TerrainLayer> layers;          // index = world layer; an entry without an albedo is unused and takes no array layer
    renderer::StochasticSettings stochastic;   // the layers read through two Voronoi cells (manual 15, "Stochastic sampling")
    assets::Image colour_map;                  // RGBA8 over the whole grid (row 0 the -z edge), alpha the smoothness; empty: none
    std::string colour_map_file;               // external 8-bit colour map image path; empty: bake from far tiles and layer means
    std::uint32_t colour_quads_x = 0, colour_quads_z = 0;  // the colour map's extent in tile quads, 0: the grid's
    std::uint32_t layer_size = 0;              // the arrays' texels at most (top mips dropped, a profile's value); 0: the first layer's size
    bool normal_maps = true;                   // false: no normal array is built (the low profile reads none)
    bool mask_maps = true;                     // false: no mask array is built, the layers read their constants and blend bilinearly
    bool heights_only = false;                 // the masks serve the relief alone: those of the layers with a depth, and no draw reads one
    bool stochastic_sampling = true;           // false: plain layer tiling even when the table enables stochastic cells
    float height_blend = 0;                    // the height blend's depth in the masks' height units (0 to 1); 0: the bilinear blend
    bool albedo_srgb = true;                   // false: stored-byte mips and mean colour, RGBA8Unorm or BC7Unorm layer arrays
    bool colour_map_srgb = true;               // false: stored-byte mips down to 1x1 and RGBA8Unorm; true: sRGB and BC3Srgb
    float colour_map_smoothness = 0.15f;       // alpha fill for external colour maps without an alpha channel
    LayerCompression compression = LayerCompression::BC7;
    unsigned workers = 0;                      // threads that encode the arrays; 0: every CPU the process may use
    PrebakedTerrainLayers prebaked;            // populated from terrain.layers.json + cache/derived/ when present
    std::string surface_material;              // path to a graph .material.json relative to assets_dir; empty: built-in JAGE/Terrain
    std::string assets_dir;                    // project assets directory used to resolve surface_material, graph, includes and textures
    renderer::MaterialTextureLoader surface_texture_load;
    renderer::MaterialTextureImportLoader surface_texture_import_load;
    std::shared_ptr<const detail::EncodedTerrainMaterial> encoded;  // StreamedTerrain::prepare's: the layers and colour map no prebaked table holds
    std::shared_ptr<detail::StagedTerrainMaterial> staged;          // StreamedTerrain::stage's: all of them in upload buffers
};
// Top-level options read from a world's layers.json without decoding any layer image.
struct TerrainLayerTableOptions {
    renderer::StochasticSettings stochastic;  // the table's "stochastic" object (manual 42, "Material")
    bool albedo_srgb = true;
    bool compression_set = false;
    LayerCompression compression = LayerCompression::BC7;
    std::string colour_map_file;               // resolved path beside layers.json when present
    bool colour_map_srgb = true;
    float colour_map_smoothness = 0.15f;
    float height_blend = 0;                    // the table's "height_blend"
    bool has_masks = false;                    // a layer names a "mask"
    bool has_depths = false;                   // one of them gives it a depth
};
[[nodiscard]] bool read_layer_table_options(std::string_view path, TerrainLayerTableOptions& out, std::string& error);
// Deterministic hash of a world's layer table JSON (zero PNG reads) or synthetic layer count, matched by terrain.layers.json at start.
[[nodiscard]] bool terrain_layers_descriptor_hash(std::string_view layers_json_path, std::uint32_t synthetic_count, core::Sha256& out, std::string& error);
// Deterministic hash of the referenced layer albedo/normal PNG files (or synthetic layer count), checked on writable mounts only.
// Once `stop` is true it ends before the next file with the error "stopped".
[[nodiscard]] bool terrain_layers_sources_hash(std::string_view layers_json_path, std::uint32_t synthetic_count, core::Sha256& out, std::string& error, const std::atomic<bool>* stop = nullptr);
struct DerivedTerrainLayersResult {
    std::string json;
    std::vector<core::Sha256> keys;
    std::uint64_t derived = 0, cached = 0;
    std::vector<std::string> source_files;  // absolute paths of albedo/normal/colour-map PNGs read from layers.json
};
// Derives every layer albedo/normal array slice and the far colour map into `cache` and writes the terrain.layers.json descriptor. `stop` as above:
// the slices made until then stay in the cache.
[[nodiscard]] bool derive_streamed_terrain_layers(assets::DerivationCache& cache, std::span<const std::uint8_t> far_bytes, const TerrainMaterial& m, std::uint32_t colour_texels,
                                                  std::string_view profile, const core::Sha256& layers_hash, const core::Sha256& sources_hash, DerivedTerrainLayersResult& out, std::string& error,
                                                  const std::atomic<bool>* stop = nullptr);
// Validates terrain.layers.json against the running profile's settings (`expected_sources_hash` checked when non-null) and loads every blob from `cache`.
[[nodiscard]] bool load_streamed_terrain_layers(std::string_view json_text, assets::DerivationCache& cache, std::uint32_t expected_layer_size, bool expected_normals,
                                                LayerCompression expected_compression, const core::Sha256& expected_layers_hash, const core::Sha256* expected_sources_hash,
                                                std::span<const std::uint8_t> far_bytes, std::uint32_t expected_colour_texels, PrebakedTerrainLayers& out, std::string& error,
                                                bool expected_albedo_srgb = true, bool expected_colour_map_srgb = true, bool expected_colour_map_external = false,
                                                bool expected_masks = false, bool expected_heights_only = false);
// The colour of every grid texel from the paint of `tiles` and each layer's mean colour, `texels` per chunk axis.
class WorldTiles;
[[nodiscard]] bool bake_colour_map(WorldTiles& tiles, const TerrainMaterial& m, std::uint32_t texels, assets::Image& out, std::string& error);
// A project without a material table starts with meadow and rock.
[[nodiscard]] std::vector<TerrainLayer> starting_layers(std::uint32_t count);
// Generated layers for tests and probes: `count` distinct colours with a checker of two tones and a normal map of bumps, `size` texels.
[[nodiscard]] std::vector<TerrainLayer> synthetic_layers(std::uint32_t count, std::uint32_t size);
// Generated mask maps for those layers: even layers stones (round tops standing high, occlusion in the gaps), odd layers sand (low, flat).
void synthetic_masks(std::vector<TerrainLayer>& layers, std::uint32_t size);
// A mask map's mean, stored bytes / 255 per channel.
[[nodiscard]] std::array<float, 4> mask_mean(const assets::Image& mask);
// The masks a profile loads: all for the shading, for the relief alone the heights of the layers with a depth
void take_masks(TerrainMaterial& m, const renderer::RenderSettings& s, bool depths) noexcept;
// Sizes and means that stand in for the decode of a lazy load_layer_table.
struct KnownTerrainLayers {
    std::uint32_t albedo_size = 0;                 // the first used layer's
    std::vector<PrebakedTerrainLayerMeta> layers;  // by world_index
};
// A layer table file (manual 42, "Material"): {"layers": [{"index", "albedo", "normal", "tile_x", "tile_z", "smoothness", ...}]}, paths beside it.
// `lazy`: the layers keep their files, the arrays' build decodes them one at a time, so they are never all in memory at once.
[[nodiscard]] bool load_layer_table(std::string_view path, std::vector<TerrainLayer>& out, std::string& error, bool lazy = false, const KnownTerrainLayers* known = nullptr);
[[nodiscard]] bool load_layer_table(std::string_view path, TerrainMaterial& out, std::string& error, bool lazy = false, const KnownTerrainLayers* known = nullptr);
// What a terrain.layers.json of the same table and images says of its layers, whatever the heights it was derived for.
[[nodiscard]] bool known_terrain_layers(std::string_view json, const core::Sha256& layers_hash, const core::Sha256& sources_hash, KnownTerrainLayers& out);
// Layer images load_layer_table decoded in this process.
[[nodiscard]] std::uint64_t layer_images_decoded() noexcept;
// Reads optional top-level "surface_material" from a layer table JSON without reading any PNGs.
[[nodiscard]] bool read_layer_table_surface_material(std::string_view path, std::string& out, std::string& error);
// The layer material a project's client draws (manual 42, "Streaming"): the table `layers` or streaming.client.terrain_layers
// names, read lazily with its options and surface material; without one, generated layers for the world's `world_layers`.
[[nodiscard]] bool project_material(const scene::Project& project, std::uint32_t world_layers, std::string_view layers, std::uint32_t layer_size, TerrainMaterial& out, std::string& error);

// Why a terrain answers no sample although a graph asks for one. RecordLimit: a texture slots device, the slots' texels pass one record buffer.
enum class TerrainSampleError : std::uint8_t { None, RecordLimit };
[[nodiscard]] constexpr std::string_view terrain_sample_error_name(TerrainSampleError e) noexcept { return e == TerrainSampleError::RecordLimit ? "record-limit" : "none"; }

struct TerrainStats {
    std::uint32_t resident = 0, slots = 0;
    std::uint32_t selected = 0, camera_nodes = 0, shadow_nodes = 0, shadow_draws = 0;
    std::array<std::uint32_t, kMaxLevels> per_level{};
    std::uint64_t vertices = 0;                 // camera draw: patch vertices times nodes
    std::int64_t select_ns = 0;                 // CPU of the last camera's selection and culling, every view
    std::uint64_t gpu_bytes = 0;                // the slot array, the patch mesh, the last frame's node buffers
    std::uint64_t upload_bytes = 0;             // slot uploads since creation
    std::uint64_t upload_value = 0;             // the graphics queue value of the newest slot copy
    std::uint32_t hole_nodes = 0, hole_draws = 0;  // the camera's nodes drawn by the holes variant, the draws of every pass with it
    std::uint32_t layers = 0, layer_size = 0;   // array layers and their texels
    std::uint64_t layer_bytes = 0, colour_bytes = 0, surface_bytes = 0;  // the layer arrays, the colour map, the slots' surface maps and second layers
    std::uint32_t mask_layers = 0;              // array layers of the mask array (its bytes are in layer_bytes)
    std::uint64_t mask_bytes = 0;
    double encode_ms = 0;                       // building and encoding the layer arrays at creation
    std::uint32_t clamped_nodes = 0;            // a far terrain's camera nodes coarser than the camera asks (their chunks not resident)
    std::uint64_t sample_bytes = 0;             // the terrain sample directory block written for the last frame, 0 when none
    std::uint32_t sample_collisions = 0;        // resident near chunks displaced in the directory table in the last frame
    std::int64_t sample_ns = 0;                 // CPU of the last frame's terrain sample block write
    std::uint64_t sample_record_bytes = 0;      // a texture slots device: the record buffer of the block, the layer records and the slots' texels
    TerrainSampleError sample_error = TerrainSampleError::None;  // set in the frame the sample was refused, None in a frame that wrote it
    std::uint64_t sample_needed_bytes = 0;      // under RecordLimit the bytes the record buffer would take
    std::uint32_t relief_nodes = 0, relief_tiles = 0;  // the last frame's nodes of the relief's draws in every pass, the field's tiles made for it
    std::uint64_t relief_bytes = 0;             // the fields' textures, 0 without a relief
    std::uint64_t sample_limit_bytes = 0;       // under RecordLimit the bytes a record buffer of the device holds
    // the reflection probes' faces of the last frame that drew one, which every other figure leaves out
    std::uint32_t probe_nodes = 0, probe_shadow_nodes = 0;
    std::int64_t probe_ns = 0;
};

// What vegetation grows on (manual 48, "Drawing"): slot arrays, quads, base, quantum, layer remap, the array layers' mean colours.
struct TerrainGround {
    rhi::TextureHandle codes, surface;             // the slot arrays: (samples + 2)^2 codes a slot, the surface map with its apron
    std::uint32_t codes_index = 0xFFFFFFFFu, surface_index = 0xFFFFFFFFu;  // their global table indices; none on a texture slots device
    std::uint32_t quads = 0;
    double base = 0, quantum = 0, spacing = 0;     // metres of code 0, per code, per quad
    std::array<std::uint8_t, 256> remap{};         // world layer to array layer, kCutQuad kept
    std::vector<std::array<float, 3>> means;       // per array layer
};
// Draws a world's terrain through one renderer: add tiles to slots, the renderer's frames draw them in the forward, depth-normals
// and shadow passes as one instanced draw each.
class TerrainRenderer {
public:
    // `slots` fixed slots of (samples + 2)^2 texels; false with `error` when the world's samples have no level structure or a GPU call fails.
    [[nodiscard]] static std::unique_ptr<TerrainRenderer> create(renderer::Renderer& r, const scene::WorldTerrain& t, const scene::WorldGrid& g, std::uint32_t slots, const TerrainMaterial& material, std::string& error);
    ~TerrainRenderer();
    [[nodiscard]] static TerrainRenderer* of(const renderer::Renderer& renderer) noexcept;
    [[nodiscard]] std::uint64_t tile_revision() const noexcept;
    [[nodiscard]] const scene::WorldTerrain& block() const noexcept;
    [[nodiscard]] const scene::WorldGrid& grid() const noexcept;
    [[nodiscard]] std::shared_ptr<const RenderTile> snapshot(std::uint32_t cx, std::uint32_t cz) const;
    TerrainRenderer(const TerrainRenderer&) = delete;
    TerrainRenderer& operator=(const TerrainRenderer&) = delete;
    // The tile into a free slot (one copy into the array); false when every slot is taken or the tile is another size.
    [[nodiscard]] bool add(RenderTile tile, std::string& error);
    // A resident tile's heights changed inside `rect`, copied into its slot in place: `codes` as tile_from_codes takes them. Between frames.
    [[nodiscard]] bool update(std::uint32_t cx, std::uint32_t cz, const TileRect& rect, std::span<const std::uint16_t> codes, std::uint32_t apron, std::string& error);
    // The same for its surface map: `quads` (samples + 1)^2 world layers or kCutQuad as tile_from_codes takes them, `rect` in quads.
    [[nodiscard]] bool update_surface(std::uint32_t cx, std::uint32_t cz, const TileRect& rect, std::span<const std::uint8_t> quads, std::string& error, std::span<const std::uint16_t> blend = {});
    void remove(std::uint32_t cx, std::uint32_t cz);  // the slot frees after the frames in flight
    [[nodiscard]] bool resident(std::uint32_t cx, std::uint32_t cz) const noexcept;
    [[nodiscard]] const RenderTile* tile(std::uint32_t cx, std::uint32_t cz) const noexcept;
    void set_level_tint(bool on) noexcept;  // each level's nodes tinted (captures and the border close-up)
    void set_morph(bool on) noexcept;  // false: the vertices stay on their level's grid (the crack check's control, which must crack)
    void set_uniform_level(int level) noexcept;  // every node at this level, whole and unmorphed (the crack check's views); -1 off
    [[nodiscard]] const TerrainStats& stats() const noexcept;
    // CPU bytes of the colour map kept for the scene clipmap: one encoded mip, and its texels while a clipmap reads the terrain.
    [[nodiscard]] std::uint64_t clipmap_colour_bytes() const noexcept;
    [[nodiscard]] std::uint32_t slot_of(std::uint32_t cx, std::uint32_t cz) const noexcept;  // 0xFFFFFFFF when not resident
    [[nodiscard]] std::uint32_t slot_edits(std::uint32_t slot) const noexcept;               // how often `update` or `update_surface` changed the slot in place
    [[nodiscard]] TerrainGround ground() const;
    // The shader's sample normals (csTerrainNormals) at (x, z, slot) triples, three floats each: the GPU half of the normals test.
    [[nodiscard]] bool read_sample_normals(std::span<const std::uint32_t> xz_slot, std::vector<float>& out, std::string& error);
    // The shader's layer blend (csTerrainSurface) at (x, z, slot) chunk positions in 1/64 samples at the layer arrays' mip `mip`: albedo
    // and normal, six floats each; the GPU half of the border column test.
    [[nodiscard]] bool read_surface(std::span<const std::uint32_t> xz_slot, std::uint32_t mip, std::vector<float>& out, std::string& error);
    // World-space terrain sample probe (csTerrainSampleAt) at (x, y, z) triples with footprint `gradient`: 10 floats a point
    // (source, height, albedo, normal, smoothness, valid).
    [[nodiscard]] bool read_sample_at(std::span<const float> xyz, float gradient, std::vector<float>& out, std::string& error);
    [[nodiscard]] std::span<const std::uint32_t> last_sample_words() const noexcept;
    // The last frame drew all of its relief: its programs are made and the water of its low places is found (captures and tests wait for it).
    [[nodiscard]] bool relief_settled() const noexcept;
    // The terrain's own height at a place and the metres its drawn relief lies over it; false while it is not known (Renderer::terrain_relief).
    [[nodiscard]] bool relief_height(double x, double z, float& ground, float& height) const noexcept;
    // The drawn relief around a view's camera for what the GPU stands on the terrain: the words its shaders read (`veg_relief` of
    // shadergraph_vegetation.slang), the metres it moves the ground by at most and its state; no words without one.
    struct GroundRelief { std::vector<std::uint32_t> words; float reach = 0; std::uint64_t version = 0; };
    [[nodiscard]] GroundRelief ground_relief(const renderer::ProceduralView& view) const;
    void set_hole_casters(bool on) noexcept;  // false: cut nodes cast through the plain variant (the holes check's control)
    // Tests: recorded ahead of each slot copy and of each pass of the relief, into its command list (a slow producer the frames' order has to wait for); empty: none.
    void set_upload_prologue(std::function<void(rhi::CommandList&)> prologue);

    // This terrain draws as the far terrain around `near` (manual 42, "Streaming"): its tiles kFarStride times coarser than near's, its
    // levels near's from log2(kFarStride) up, near's material through the colour map alone, nothing where a near tile is resident.
    [[nodiscard]] bool set_far(const TerrainRenderer& near_renderer, std::string& error);
    void set_morph_top(bool on) noexcept;           // the coarsest level morphs into the next, as a far terrain continues it
    void set_rendering_layers(std::uint32_t mask) noexcept;  // the lights and decals it and its far terrain take, 1 by default
    [[nodiscard]] std::uint32_t rendering_layers() const noexcept;  // the mask it draws with: its near terrain's for a far one
    [[nodiscard]] bool slot_free() const noexcept;  // add would find a slot no frame in flight reads
    [[nodiscard]] const SampleFrame& last_frame() const noexcept;
    [[nodiscard]] const std::vector<TerrainNode>& last_nodes() const noexcept;  // the last camera's selection, unculled
    // The nodes of last_nodes() the last camera drew, in draw order: the plain ones front to back, then the cut ones front to back.
    [[nodiscard]] std::span<const std::uint32_t> last_draw_order() const noexcept;
    [[nodiscard]] std::span<const RenderTile* const> slots() const noexcept;   // by slot, null where free
    struct Impl;
private:
    explicit TerrainRenderer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Tiles of a world folder (a streamed world's come through the client packages): heights read and baked with their apron.
using HeightFn = float (*)(std::int64_t sx, std::int64_t sz, const void* user);
class WorldTiles {
public:
    [[nodiscard]] bool open(const scene::Project& project, std::string_view world, std::string& error);
    // A world without files: the heights of global samples from `height` (a test's ridge), or the generator's of `seed` (manual 42).
    [[nodiscard]] bool open_function(const scene::WorldTerrain& t, const scene::WorldGrid& g, HeightFn height, const void* user, std::string& error);
    [[nodiscard]] bool open_synthetic(std::uint32_t count_x, std::uint32_t count_z, std::uint32_t cell, std::uint32_t samples, std::uint64_t seed, std::string& error, std::uint32_t layers = 0);
    // The quads of a world without files: the world layer index of global quad (qx, qz), kCutQuad for a cut one.
    using QuadFn = std::uint8_t (*)(std::int64_t qx, std::int64_t qz, const void* user);
    void set_quads(QuadFn quads, const void* user) noexcept { quads_ = quads; quads_user_ = user; cached_.clear(); }
    // terrain.blend's word of global quad (qx, qz) in a world without files.
    using BlendFn = std::uint16_t (*)(std::int64_t qx, std::int64_t qz, const void* user);
    void set_blends(BlendFn blends, const void* user) noexcept { blends_ = blends; blends_user_ = user; cached_.clear(); }
    [[nodiscard]] std::uint64_t synthetic_seed() const noexcept { return seed_; }
    [[nodiscard]] std::uint32_t synthetic_layers() const noexcept { return layers_; }
    [[nodiscard]] const scene::WorldTerrain& terrain() const noexcept { return terrain_; }
    [[nodiscard]] const scene::WorldGrid& grid() const noexcept { return grid_; }
    // The chunk's tile baked with its neighbours' samples; heights are cached per chunk (at most `cache` chunks).
    [[nodiscard]] bool bake(std::uint32_t cx, std::uint32_t cz, RenderTile& out, std::string& error);
    // The chunk's quads (world layer index, kCutQuad where cut), quads^2; null without a tile.
    [[nodiscard]] const std::vector<std::uint8_t>* quads(std::uint32_t cx, std::uint32_t cz);
    std::uint32_t cache = 128;
private:
    struct Cached;
    [[nodiscard]] Cached* load(std::uint32_t cx, std::uint32_t cz);
    [[nodiscard]] const std::vector<float>* heights(std::uint32_t cx, std::uint32_t cz);
    std::string dir_;
    std::shared_ptr<const platform::ResolvedRoot> root_;  // the project's: each tile file is checked below it at its read
    HeightFn height_ = nullptr;
    const void* user_ = nullptr;
    QuadFn quads_ = nullptr;
    const void* quads_user_ = nullptr;
    BlendFn blends_ = nullptr;
    const void* blends_user_ = nullptr;
    std::uint64_t seed_ = 0;
    std::uint32_t layers_ = 0;
    scene::WorldTerrain terrain_;
    scene::WorldGrid grid_;
    struct Cached { std::uint32_t cx, cz; std::uint64_t used; std::vector<float> heights; std::vector<std::uint8_t> quads; std::vector<std::uint16_t> blend; bool present; };
    std::vector<Cached> cached_;
    std::uint64_t clock_ = 0;
};

// The acceptance checks of the drawing (manual 15, "Terrain"), shared by the tests, the probes and `jage terrain render`.
struct CrackOptions {
    std::uint32_t width = 384, height = 216;
    std::uint64_t seed = 1;          // the level pair of each border
    std::uint32_t borders = 0;       // 0: every border of the world
    bool pairs = true;               // besides: each pair L / L + 1 at one border
    bool morph = true;               // false: the control, whose T-junctions must show as cracks
    bool ridge = true;               // besides: the ridge view, morph chains of several levels at a four-tile corner
};
struct CrackReport {
    std::uint32_t borders = 0, views = 0, pairs_matched = 0;
    std::array<std::uint32_t, kMaxLevels> pair_views{};   // views whose border showed L / L + 1, by L
    std::uint64_t covered = 0, cracks = 0;                // pixels both uniform views cover; of them uncovered in the frame below covered ones
    std::uint64_t silhouette = 0;                         // uncovered with open sky above: the silhouette, not a hole
    std::vector<std::string> failures;
    double seconds = 0;
    // the ridge view: 200 m walls beside the x and z borders of 2 x 2 tiles, drawn tiles, border vertices whose chain runs through two
    // levels or more (x border, z border), node edges two levels apart, pixels as above
    std::uint32_t ridge_tiles = 0, ridge_two_apart = 0;
    std::array<std::uint32_t, 2> ridge_long_chains{};
    std::uint64_t ridge_covered = 0, ridge_cracks = 0, ridge_silhouette = 0;
};
// Per border: the camera placed so its two tiles draw a seeded pair L / L + 1 there, the frame against the two uniform views
// (every node at L, every node at L + 1); a crack is a pixel both uniform views cover and the frame does not.
[[nodiscard]] bool check_cracks(rhi::Device& dev, WorldTiles& tiles, const CrackOptions& o, CrackReport& out, std::string& error);
// The vertex model at every border of `tiles` between the resident chunks: the positions both sides give, by camera.
struct BorderModelReport { std::uint32_t edges = 0, vertices = 0, unmatched = 0; };
void check_border_model(std::span<const RenderTile* const> slots, const SampleFrame& f, const LodRanges& ranges, const schema::Vec3& camera, std::span<const TerrainNode> nodes, BorderModelReport& out);
// 2 x 2 tiles of 513 against one of 1025 with the same heights, lit with shadows: the largest channel difference and the 2 x 2 frame;
// with `layers`, painted with that many generated layers (the generator's paint) and the colour map beyond `colour_distance`.
struct TwinReport { std::uint32_t width = 0, height = 0, max_difference = 0; std::uint64_t differing = 0; std::vector<std::uint8_t> frame; };
// `textures`: the layers drawn (their count paints the tiles) in place of `layers` generated ones; `filtering` the material samplers' rule.
[[nodiscard]] bool compare_twin_tiles(rhi::Device& dev, std::uint32_t width, std::uint32_t height, TwinReport& out, std::string& error, std::uint32_t layers = 0, float colour_distance = 1000,
                                      const std::vector<TerrainLayer>* textures = nullptr, assets::AnisotropicFiltering filtering = assets::AnisotropicFiltering::Enable);
// The same comparison of two given worlds over the same 1024 m, such as a world edited in 2 x 2 tiles and in one.
[[nodiscard]] bool compare_twin_tiles(rhi::Device& dev, WorldTiles& split, WorldTiles& whole, std::uint32_t width, std::uint32_t height, TwinReport& out, std::string& error, std::uint32_t layers = 0,
                                      float colour_distance = 1000, const std::vector<TerrainLayer>* textures = nullptr,
                                      assets::AnisotropicFiltering filtering = assets::AnisotropicFiltering::Enable);
// The layer blend at every border column of `n` x `n` chunks from both of its tiles at each mip 0 to `mips` - 1, against each other.
struct SurfaceBorderReport { std::uint32_t points = 0, mips = 0, unequal = 0, mask_layers = 0; float largest = 0; };
[[nodiscard]] bool check_surface_borders(rhi::Device& dev, WorldTiles& tiles, const TerrainMaterial& m, std::uint32_t cx, std::uint32_t cz, std::uint32_t n, std::uint32_t mips, SurfaceBorderReport& out, std::string& error);
// A hole of 6 x 4 quads in a 2 x 2 world: the pixels it opens in the forward pass (the clear colour through it), in the depth-normals
// prepass (a receiver under it is what the prepass sees there) and in the casters (the receiver lit through it), each with its control.
struct HolesReport {
    std::uint32_t cut_quads = 0, hole_chunks = 0, hole_nodes = 0, hole_draws = 0;
    std::uint64_t footprint = 0, open = 0, open_outside = 0;   // forward: pixels of the hole's footprint, those showing the clear colour, clear ones elsewhere
    std::uint64_t far_open = 0, far_footprint = 0;               // forward from 300 m higher, the cut nodes at `far_level`
    std::uint32_t far_level = 0;
    std::uint64_t prepass_open = 0, prepass_footprint = 0, prepass_outside = 0;  // depth-normals: footprint pixels where it saw the receiver, others where it did
    std::uint64_t receiver = 0, receiver_lit = 0, control_lit = 0;  // the receiver under the hole: its pixels, lit ones, lit ones with the casters uncut
};
[[nodiscard]] bool check_holes(rhi::Device& dev, std::uint32_t size, HolesReport& out, std::string& error);
// The same check at the cut quads of chunk (cx, cz) of `tiles` (the large-world game's 022_026), the view straight down over their box.
[[nodiscard]] bool check_holes(rhi::Device& dev, WorldTiles& tiles, std::uint32_t cx, std::uint32_t cz, std::uint32_t size, HolesReport& out, std::string& error);
// The shader's sample normals at every shared sample of the borders in `n` x `n` chunks from (cx, cz), both sides, against the CPU model.
struct NormalsReport { std::uint32_t samples = 0, gpu_cpu_unequal = 0, sides_unequal = 0; };
[[nodiscard]] bool check_normals(rhi::Device& dev, WorldTiles& tiles, std::uint32_t cx, std::uint32_t cz, std::uint32_t n, NormalsReport& out, std::string& error);
// A ridge across a chunk border at a level change under a sun 5 degrees high, from above: pixels inside its shadow that are lit; then the ridge out of view, then the band seen in perspective across the cascades.
struct LeakReport { std::uint64_t shadowed = 0, leaks = 0, offview_shadowed = 0, offview_leaks = 0, control = 0, control_lit = 0, cascade_shadowed = 0, cascade_leaks = 0; std::uint32_t cascades = 0, border_level_fine = 0, border_level_coarse = 0; };
[[nodiscard]] bool check_grazing_leaks(rhi::Device& dev, std::uint32_t size, LeakReport& out, std::string& error);

}  // namespace jage::terrain
