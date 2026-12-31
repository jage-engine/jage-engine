#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jage/spline/spline.hpp"
#include "jage/terrain/region.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::spline {

[[nodiscard]] bool prepare_terrain_corridor(std::string_view directory, const scene::WorldTerrain& block,
                                          const scene::WorldGrid& grid, const Curve& curve, const SplineCorridor& corridor,
                                          terrain::StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root = nullptr, const SplineSweep* sweep = nullptr);

// The corridor layer of a world (manual 36, "Corridor ground"): the corridors in the order of their first application, each with the
// global samples it may have changed, and what lay below them and what they gave: heights, ground layers, plants taken out of a bed.
struct CorridorGround {
    struct Corridor { std::uint64_t stable = 0; std::uint32_t rect[4] = {0, 0, 0, 0}; bool adopted = true; };  // global samples x0 z0 x1 z1, inclusive; not adopted: its samples come from a version 1 file and their `own` is not a number
    struct Sample { std::uint32_t x = 0, z = 0; float height = 0, own = 0; };  // height: below the corridors; the ground less `own` is a stroke on top
    struct Quad { std::uint32_t x = 0, z = 0; terrain::QuadLayers below, own; };  // layers that are not `own` are a stroke on top
    struct Plant { std::uint32_t x = 0, z = 0, below = 0; };                       // a cell of vegetation.cells the bed emptied
    std::vector<Corridor> corridors;
    std::vector<Sample> samples;  // ascending by z, then x, as the two below
    std::vector<Quad> quads;
    std::vector<Plant> plants;
    [[nodiscard]] bool empty() const noexcept { return corridors.empty() && samples.empty() && quads.empty() && plants.empty(); }
};
[[nodiscard]] std::vector<std::uint8_t> encode_corridor_ground(const CorridorGround& ground);  // empty for an empty ground
[[nodiscard]] bool decode_corridor_ground(std::span<const std::uint8_t> bytes, CorridorGround& out, std::string& error);

// The global samples a corridor's band covers, clipped to the world.
[[nodiscard]] bool corridor_rect(const scene::WorldTerrain& block, const scene::WorldGrid& grid, const Curve& curve, const SplineCorridor& corridor,
                               std::uint32_t rect[4], std::string& error, const SplineSweep* sweep = nullptr);
// One corridor of the world as it stands: its curve in the world and its parameters. One that ends in another water is built after
// the corridor it ends in, and near its end the lower of the two beds stands.
struct CorridorRun {
    const Curve* curve = nullptr;
    SplineCorridor corridor;
    std::optional<SplineSweep> sweep{};
    std::uint64_t stable = 0;
    bool mouth = false;
    std::uint64_t receiver = 0;
};
// The strokes a rebuild takes away: those in the band of `of`, one of its runs, and those where no corridor's band is any more.
struct StrokeDrop { const CorridorRun* of = nullptr; std::uint64_t dropped = 0; };
// Whether the corridor names a ground layer for any of its zones.
[[nodiscard]] bool lays_layers(const SplineCorridor& corridor) noexcept;
// The names of layers the corridor lays that the world's palette lacks, each once.
[[nodiscard]] std::vector<std::string> unknown_layers(const SplineCorridor& corridor, const scene::WorldTerrain& block);
// What the corridors give a rectangle beside its heights: the layers of its quads, and the beds that hold no plants.
struct BedPlants {
    std::vector<std::uint8_t> bare;  // per quad: 1 in a bed that holds no plants; empty when no corridor clears them
    std::vector<std::uint8_t> drop;  // per quad: 1 where what a person set goes; empty without a StrokeDrop
};
struct CorridorPaint {
    terrain::QuadPatch quads;                    // of the rectangle of samples; empty when no corridor lays a layer there or ever did
    std::vector<CorridorGround::Quad> covered;
    BedPlants plants;
};
// Layers named by the old index moved to the new one; an index beyond `remap` stays.
void remap_corridor_layers(CorridorGround& ground, std::span<const std::uint32_t> remap);
// The cells of vegetation.cells in a rectangle of quads, row by row: cells of `bare` emptied, those a bed left given back, and a plant
// set into a bed since stays unless `drop` holds 1 there. `ground.plants` follows; false when nothing changed.
bool clear_corridor_plants(CorridorGround& ground, const std::uint32_t rect[4], std::span<const std::uint8_t> bare, std::span<std::uint32_t> cells, std::span<const std::uint8_t> drop = {});
// The heights prepare_corridor_ground gives `rect` (inside the world), and the samples of it inside a run's band; reads files, writes nothing.
[[nodiscard]] bool build_corridor_ground(std::string_view directory, const scene::WorldTerrain& block, const scene::WorldGrid& grid, const std::uint32_t rect[4],
                                       std::span<const CorridorRun> runs, const CorridorGround& ground, terrain::Stamp& heights, std::vector<CorridorGround::Sample>& covered,
                                       std::string& error, const platform::ResolvedRoot* root = nullptr, StrokeDrop* drop = nullptr, CorridorPaint* paint = nullptr);
// The ground of `rect` built again: the ground below back, each run clamps it in order, and the strokes made on top since stay on top
// but for `drop`'s. `ground` takes what of `rect` lies inside a run's band and loses the rest of it; `plants` is what the beds do to them.
[[nodiscard]] bool prepare_corridor_ground(std::string_view directory, const scene::WorldTerrain& block, const scene::WorldGrid& grid,
                                         const std::uint32_t rect[4], std::span<const CorridorRun> runs, CorridorGround& ground,
                                         terrain::StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root = nullptr, StrokeDrop* drop = nullptr, BedPlants* plants = nullptr);
// The corridors not adopted yet that reach `rect`, or each other from there, by their place in `ground.corridors`, ascending.
[[nodiscard]] std::vector<std::size_t> unadopted_corridors(const CorridorGround& ground, const std::uint32_t rect[4]);
// What a version 1 ground holds beyond its corridors: on top of samples it knew, and beside them, where the corridors had changed nothing.
struct OlderStrokes { std::uint64_t on_top = 0, beside = 0; [[nodiscard]] std::uint64_t all() const noexcept { return on_top + beside; } };
// Whether the file's corridor `stable` still waits for adopt_corridor_ground; also true for a file that cannot be read.
[[nodiscard]] bool corridor_unread(std::span<const std::uint8_t> file, std::uint64_t stable) noexcept;
// Gives the samples of `group` (unadopted_corridors) their `own` heights from its `runs` as they stand; the terrain's files stay. A sample
// of `strokes.beside` is left out, so the ground as it stands there is the ground below and comes back whatever is dropped later.
[[nodiscard]] bool adopt_corridor_ground(std::string_view directory, const scene::WorldTerrain& block, const scene::WorldGrid& grid,
                                       std::span<const std::size_t> group, std::span<const CorridorRun> runs, CorridorGround& ground,
                                       OlderStrokes& strokes, std::string& error, const platform::ResolvedRoot* root = nullptr);

}  // namespace jage::spline
JAGE_FP_STRICT_END
