#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::scene {

// A synthetic project for scale measurements: `scenes` chunk-like scene directories holding `objects` entities, a pure function of the spec.
struct SyntheticSpec {
    std::uint32_t objects = 225'790;
    std::uint32_t scenes = 1'024;
    std::uint64_t seed = 1;
};

[[nodiscard]] bool generate_synthetic_project(std::string_view folder, const SyntheticSpec& spec, std::string& error);
[[nodiscard]] std::string synthetic_scene_name(std::uint32_t index);  // chunk-0000, chunk-0001, ...
// The generator's terrain height at global sample (sx, sz) of a world generated with `seed` (manual 42, "Generator").
[[nodiscard]] float synthetic_terrain_height(std::int64_t sx, std::int64_t sz, std::uint64_t seed);
// The generator's world layer of global quad (qx, qz), 16 x 16 quad patches over `layers` (manual 42, "Generator").
[[nodiscard]] std::uint8_t synthetic_terrain_paint(std::int64_t qx, std::int64_t qz, std::uint64_t seed, std::uint32_t layers);

// The shape of a per-chunk count: nearest-rank p50, p90, p99, the maximum and the total; the minimum is 1.
struct Distribution {
    std::uint32_t p50 = 0, p90 = 0, p99 = 0, max = 0;
    std::uint64_t total = 0;
};
[[nodiscard]] std::uint32_t nearest_rank(std::uint32_t percent, std::uint32_t n) noexcept;  // the 0-based rank of a percentile of n sorted values
// `n` ascending counts whose nearest-rank p50, p90, p99 and maximum are the distribution's and whose sum is its total (integer arithmetic only).
[[nodiscard]] bool distribution_counts(const Distribution& d, std::uint32_t n, std::vector<std::uint32_t>& out, std::string& error);

// How the generator writes the content: as a world of chunk directories, as one scene, or as one scene per cell (Convert to World's inputs).
enum class WorldLayout : std::uint8_t { World, Scene, Cells };

// A world of count_x x count_z chunks under scenes/<name>/chunks/<key>/ whose entity and collider counts follow the distributions.
struct WorldSpec {
    WorldLayout layout = WorldLayout::World;
    std::string name = "world";
    std::uint32_t count_x = 32, count_z = 32;
    std::uint32_t cell = 512;           // metres
    Distribution entities, colliders;   // colliders: entities with a Collider, never more than the chunk's entities
    std::uint32_t far_reaching = 0;     // chunks holding one volume that reaches more than 1024 m past their footprint
    std::uint32_t outliers = 0;         // chunks holding one object far outside the world
    std::uint32_t terrain = 0;          // samples per axis of every chunk's terrain.heights over its cell; 0: no terrain
    std::uint32_t paint = 0;            // with terrain: a world layer table of this many layers and every chunk's terrain.paint
    std::uint32_t holes = 0;            // with terrain: this many chunks with a 6 x 4 quad hole at their centre in terrain.holes
    double origin_x = 0, origin_z = 0;  // the grid's corner: the large-world game's source space has 0, its Unity space -8192
    std::vector<std::string> render;    // the render palette's models and images (manual 41); empty: no render components
    std::uint32_t render_copies = 16;
    std::uint64_t seed = 1;
    // graph chunks (manual 41, the generated test world): interiors under the ground, each with a door to the cell above
    // it, every second one to a cell two away; a start region deep under the grid's centre, reached by teleporters, with one out
    std::uint32_t interiors = 0;
    std::uint32_t interior_entities = 64;
    std::string start_region;
    std::uint32_t teleporters = 4;
    // a runtime layer (manual 41, "Runtime layers"): this many trees per cell in chunks/<key>@vegetation, the world's second layer
    std::uint32_t vegetation = 0;
};
struct WorldReport {
    std::vector<std::uint32_t> entities, colliders;     // per chunk, in the order z * count_x + x
    std::vector<std::uint32_t> far_reaching, outliers;  // chunk indices, ascending
    std::vector<std::string> interiors;                 // graph chunk names, as made
    std::vector<std::uint32_t> interior_cells, interior_doors;  // per interior: the cell it lies under, the cell its door leads to
    std::vector<std::uint32_t> teleporter_cells;        // cells with a teleporter into the start region, ascending
    std::uint32_t start_exit = 0;                       // the cell the start region's teleporter leads to
    std::uint64_t vegetation = 0;                       // trees on the vegetation layer
    std::vector<std::uint64_t> meshes, materials;       // the render palette's asset ids
    std::vector<std::uint32_t> pairs;                   // per chunk: the meshes and the materials it draws from the palette
    std::vector<std::uint32_t> holes;                   // the chunks with a hole, ascending
};
[[nodiscard]] std::string interior_name(std::uint32_t index);  // interior-000, interior-001, ...
// How many palette meshes (and materials) a chunk of `entities` draws: its share grows with its entities, at most the palette.
[[nodiscard]] std::uint32_t render_pairs(std::uint32_t entities, std::uint32_t palette) noexcept;
// Needs the Collider component registered (the physics components); the output is a pure function of the spec.
[[nodiscard]] bool generate_synthetic_world(std::string_view folder, const WorldSpec& spec, WorldReport& report, std::string& error);

}  // namespace jage::scene

JAGE_FP_STRICT_END
