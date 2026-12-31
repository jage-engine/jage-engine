#pragma once
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>

#include "jage/scene/commands.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The headless terrain edit model (manual 42, "Headless terrain editing").
namespace jage::terrain {

inline constexpr std::string_view kSculptFile = "terrain.sculpt";
inline constexpr std::uint32_t kSculptSide = 64;
using SculptBlock = std::array<float, kSculptSide * kSculptSide>;

struct Sculpt {
    std::uint32_t samples = 0;
    std::map<std::uint32_t, SculptBlock> blocks;
    [[nodiscard]] float at(std::uint32_t x, std::uint32_t z) const;
    void set(std::uint32_t x, std::uint32_t z, float delta);
    void prune();
};

[[nodiscard]] std::vector<std::uint8_t> sculpt_bytes(const Sculpt& sculpt);
[[nodiscard]] bool check_sculpt(std::span<const std::uint8_t> bytes, std::uint32_t samples, Sculpt& out, std::string& error);
// Absence is the empty layer; an unreadable or malformed file fails. Every file is checked below `root` when one is given.
[[nodiscard]] bool read_sculpt(std::string_view directory, std::uint32_t samples, Sculpt& out, std::string& error, const platform::ResolvedRoot* root = nullptr);
// Base plus sculpt, f32 as authored; with `bake`, each sculpted height rounded to that world's u16 grid, as every bake reads it.
[[nodiscard]] bool compose_heights(std::string_view directory, std::uint32_t samples, std::span<float> heights, std::string& error, const platform::ResolvedRoot* root = nullptr,
                                   const scene::WorldTerrain* bake = nullptr);
[[nodiscard]] bool compose_sculpt(const Sculpt& sculpt, std::span<float> heights, std::string& error);
void round_sculpted(const Sculpt& sculpt, const scene::WorldTerrain& bake, std::span<float> heights) noexcept;

struct EditTile {
    scene::HeightsHead head;
    std::vector<float> base, heights;
    Sculpt sculpt;
    std::vector<std::uint8_t> paint, holes;
    std::vector<std::uint16_t> blend;            // scene::check_blend's words; empty: no quad has a second layer
};
[[nodiscard]] bool read_edit_tile(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                                  std::uint32_t x, std::uint32_t z, EditTile& out, std::string& error, const platform::ResolvedRoot* root = nullptr);

enum class Brush : std::uint8_t { Raise, Lower, Smooth, Flatten, Ramp, Noise, Stamp, Restore, Paint, Hole };
enum class StampBlend : std::uint8_t { Replace, Add, Min, Max };
enum class Falloff : std::uint8_t { Constant, Linear, Smooth };
enum class FlattenMode : std::uint8_t { Both, Cut, Fill };
inline constexpr std::uint32_t kMaxPolygonPoints = 200;
inline constexpr std::uint32_t kMaxPolygonHoles = 64;
struct Point2 {
    double x = 0, z = 0;                         // global sample coordinates from the world grid origin
};
struct Plane {
    bool set = false;
    double x = 0, z = 0;                         // reference point in global samples from the world grid origin
    float height = 0;                            // metres at (x, z)
    float slope_x = 0, slope_z = 0;              // metres per metre along +x and +z
};
struct Polygon {
    std::vector<Point2> outline;                 // 3..200 points, open, either winding; empty uses disc/capsule footprint
    std::vector<std::vector<Point2>> holes;      // optional hole outlines, each 3..200 points inside outline
    float falloff_in = 0, falloff_out = 0;       // metres inward (from outline and holes) and outward (from outline)
    [[nodiscard]] bool active() const noexcept { return !outline.empty(); }
};
struct PolygonIssue {
    int ring = -1, edge = -1;                    // ring: -1 for outline, >= 0 for hole index; edge: vertex i to (i+1)%n, -1 when none
    int other_ring = -1, other_edge = -1;
    std::string message;
};
[[nodiscard]] bool check_polygon(const Polygon& polygon, PolygonIssue& issue);
[[nodiscard]] bool check_polygon(const Polygon& polygon, std::string& error);
struct Stamp {
    std::uint32_t x = 0, z = 0, width = 0, depth = 0;
    std::vector<float> heights;
};
struct Stroke {
    Brush brush = Brush::Raise;
    double x = 0, z = 0;                         // global sample coordinates, relative to the world grid origin
    double end_x = 0, end_z = 0;                 // ramp endpoint in global samples
    float height = 0, end_height = 0;            // flatten height or ramp endpoint heights, metres
    float radius = 1, strength = 1;              // metres; blend brushes take strength in [0, 1]
    Falloff falloff = Falloff::Smooth;
    std::uint32_t seed = 0;
    float scale = 0;                             // noise: metres between its hills; 0: white noise, one value a sample
    std::uint32_t octaves = 1;                   // of noise with a scale, 1 to 8, each half as wide and half as high as the one before
    std::uint32_t layer = 0;
    bool cut = true;
    Stamp stamp;
    StampBlend stamp_blend = StampBlend::Replace;
    Polygon polygon;                             // non-empty outline replaces the disc/capsule footprint
    Plane plane;                                 // when set on Flatten, replaces scalar height
    FlattenMode mode = FlattenMode::Both;        // Flatten cut/fill restriction
};
[[nodiscard]] bool check_stroke(const Stroke& stroke, std::string& error);
// Inclusive global sample bounds of a checked stroke on a grid ending at (last_x, last_z).
[[nodiscard]] bool stroke_bounds(const Stroke& stroke, float spacing, std::uint32_t last_x, std::uint32_t last_z,
                                 std::uint32_t& x0, std::uint32_t& z0, std::uint32_t& x1, std::uint32_t& z1, std::string& error);
// Pure functions over a checked stroke; smooth_height is the immutable 3 x 3 mean around the global sample.
[[nodiscard]] float brush_weight(const Stroke& stroke, std::uint32_t x, std::uint32_t z, float spacing) noexcept;
[[nodiscard]] float brush_delta(const Stroke& stroke, std::uint32_t x, std::uint32_t z, float spacing,
                                float base, float delta, float smooth_height) noexcept;
[[nodiscard]] bool brush_quad(const Stroke& stroke, std::uint32_t x, std::uint32_t z, float spacing) noexcept;
// How much of the quad a paint stroke covers, 0 to 1, by its falloff and strength at the quad's centre.
[[nodiscard]] float quad_weight(const Stroke& stroke, std::uint32_t x, std::uint32_t z, float spacing) noexcept;
// The layers of a quad: `first` holds at least half of it, `blend` is the word of terrain.blend.
struct QuadLayers {
    std::uint8_t first = 0;
    std::uint16_t blend = 0;
    bool operator==(const QuadLayers&) const = default;
};
// `layer` laid over `weight` of the quad: of three layers the two that hold most stay and share the whole.
[[nodiscard]] QuadLayers lay_over(QuadLayers quad, std::uint8_t layer, float weight) noexcept;
// Up to four quads by their shares of one: the two layers that hold most of it, equal ones in the order they are given.
[[nodiscard]] QuadLayers mix_layers(std::span<const QuadLayers> quads, std::span<const double> shares) noexcept;

[[nodiscard]] float stamp_delta(float base, float delta, float target, StampBlend blend, float amount) noexcept;

// Gradient noise over the lattice of whole numbers, within [-1, 1]: sums and products of doubles and an integer hash, so every machine agrees.
[[nodiscard]] double lattice_noise(double x, double z, std::uint32_t seed) noexcept;

struct SampleRect {
    std::uint32_t x0 = 0, z0 = 0, x1 = 0, z1 = 0;  // half-open tile-local samples or quads
};
struct BlockDiff {
    std::uint32_t index = 0;
    bool had_before = false, has_after = false;
    SculptBlock before{}, after{};
};
enum class EditLayer : std::uint8_t { Sculpt, Paint, Holes, Blend };
struct QuadDiff {
    std::uint32_t index = 0;
    std::uint16_t before = 0, after = 0;         // a layer, 0 or 1 of a hole, or a blend word
};
struct TileDiff {
    std::string directory;
    SampleRect region;
    core::Sha256 before_hash, after_hash;
    std::vector<BlockDiff> blocks;
    EditLayer layer = EditLayer::Sculpt;
    bool had_file = false, has_file = false;
    std::vector<QuadDiff> quads;
};
struct FileDiff {
    std::string path;
    bool had_file = false, has_file = false;
    std::vector<std::uint8_t> before, after;
};
struct StrokeEdit {
    std::uint32_t samples = 0;
    std::uint64_t changed = 0;                   // changed samples, quads or entity positions, counted once
    std::vector<TileDiff> tiles;
    std::vector<FileDiff> files;
    scene::WorldTerrain palette_before, palette_after;
};
// Reads all touched tiles and smooth neighbours from disk, computes the diffs, and writes nothing.
[[nodiscard]] bool prepare_stroke(std::string_view world_directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                                  const Stroke& stroke, StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root = nullptr);
// Checks all source hashes before staging any writes; false undoes, true applies or redoes.
[[nodiscard]] bool write_edit(const StrokeEdit& edit, bool after, std::string& error, const platform::ResolvedRoot* root = nullptr);

[[nodiscard]] bool prepare_quad_stroke(std::string_view world_directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                                       const Stroke& stroke, StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root = nullptr);
enum class PaletteAction : std::uint8_t { Add, Remove, Reorder, Rename, Material };
struct PaletteEdit {
    PaletteAction action = PaletteAction::Add;
    std::uint32_t index = 0;
    std::string name;
    std::uint64_t material = 0;                   // Material: the layer's physics material asset id, 0 none
    std::vector<std::uint32_t> order;             // old indices in the new order
};
// `tables`: the texture layer tables (layers.json) whose entries name these indices; a remap moves their entries along.
[[nodiscard]] bool prepare_palette(const scene::Document& world, const PaletteEdit& palette, StrokeEdit& out, std::string& error,
                                   const platform::ResolvedRoot* root = nullptr, std::span<const std::string> tables = {});

struct LayerMaskSettings {
    std::string mask;
    double height_blend = 0;
    double depth = 0;  // the layer's relief in metres (TerrainLayer::depth)
    double level = -1;  // the mask height on the terrain's own surface (TerrainLayer::level), under 0 the image's mean
};
// Omitted fields keep their values. An empty mask restores the layer's constants.
[[nodiscard]] bool prepare_layer_mask(const std::string& path, std::uint32_t index, std::optional<std::string_view> mask, std::optional<double> blend, std::optional<double> depth,
                                      std::optional<double> level, LayerMaskSettings& result, StrokeEdit& out, std::string& error);

struct GroundTile {
    std::uint32_t x = 0, z = 0;
    std::vector<float> heights;
    std::vector<std::uint8_t> paint, holes;
    std::vector<std::uint16_t> blend;
};
using GroundBaseline = std::map<std::string, std::shared_ptr<const GroundTile>>;  // by the chunk's folder
// What the ground's functions need of a world document.
struct GroundWorld {
    std::string directory;
    scene::WorldTerrain terrain;
    scene::WorldGrid grid;
    std::vector<std::string> layers;
};
struct GroundObject {
    std::string chunk, name;
    scene::LocalId id;
    std::uint64_t stable = 0;
    bool had_ground = false, has_ground = false;
    float before = 0, after = 0;  // the ground's height
    float y = 0;                  // the object's own
};
struct ObjectSelection { std::string chunk; scene::LocalId id; };
// The folders of the tiles whose surface, paint or holes differ from the baseline.
[[nodiscard]] bool changed_tiles(const scene::Document& world, const GroundBaseline& baseline, std::vector<std::string>& out, std::string& error, const platform::ResolvedRoot* root = nullptr);
// The document open on a chunk's folder, read in place of its files; null for a chunk that is not open.
using OpenChunk = std::function<const scene::Document*(const std::string& directory)>;
// Keeps the first surface of each touched tile for comparisons throughout one editing session; a stroke waits for it, so it reads the tiles alone.
[[nodiscard]] bool capture_ground(const scene::Document& world, const StrokeEdit& edit, GroundBaseline& baseline, std::string& error, const platform::ResolvedRoot* root = nullptr);
[[nodiscard]] bool moved_objects(const scene::Document& world, const GroundBaseline& baseline, float threshold, std::vector<GroundObject>& out, std::string& error,
                                 const std::shared_ptr<const platform::ResolvedRoot>& root = {}, const OpenChunk& open = {});
// moved_objects in two halves: prepare on the thread that owns the documents, run on any thread, so a check of thousands of objects holds no frame.
class GroundCheck {
public:
    [[nodiscard]] bool prepare(const scene::Document& world, const GroundBaseline& baseline, float threshold, std::string& error,
                               const std::shared_ptr<const platform::ResolvedRoot>& root = {}, const OpenChunk& open = {});
    // `progress` after each chunk document: the root objects looked at, and how many there are. Its false stops the check: no list, the error "cancelled".
    [[nodiscard]] bool run(std::vector<GroundObject>& out, std::string& error, const std::function<bool(std::uint64_t, std::uint64_t)>& progress = {}) const;

private:
    struct Placed { GroundObject object; float x = 0, y = 0, z = 0; };
    static void place(const scene::Document& doc, std::string_view directory, std::vector<Placed>& out);
    GroundWorld world_;
    GroundBaseline baseline_;
    float threshold_ = 0;
    std::shared_ptr<const platform::ResolvedRoot> root_;
    std::vector<std::string> files_;  // the chunk documents read from disk
    std::vector<Placed> open_;        // what the open ones hold
};
// The commands that place `ids` of the chunk document on the authored surface, in tree order; `doc` is as it was on return.
[[nodiscard]] bool drop_commands(const scene::Document& world, std::string_view chunk, scene::Document& doc, std::span<const scene::LocalId> ids,
                                 std::vector<scene::Command>& out, std::string& error, const platform::ResolvedRoot* root = nullptr);
[[nodiscard]] bool prepare_drop(const scene::Document& world, std::span<const ObjectSelection> selection, StrokeEdit& out, std::string& error,
                                const std::shared_ptr<const platform::ResolvedRoot>& root = {});

}  // namespace jage::terrain

JAGE_FP_STRICT_END
