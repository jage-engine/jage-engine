#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// World terrain (manual 42): the world's u16 grid, the border validator, tile import and export.
namespace jage::platform { class ResolvedRoot; }

namespace jage::terrain {

// The world's u16 grid: round((h - base) / quantum), clamped to 0 to 65535; a pure function of h, so equal heights give equal codes.
[[nodiscard]] std::uint16_t height_code(const scene::WorldTerrain& t, float h) noexcept;
[[nodiscard]] float code_height(const scene::WorldTerrain& t, std::uint16_t code) noexcept;
// True when h is a code's height exactly, so export and import give it back bit for bit.
[[nodiscard]] bool on_grid(const scene::WorldTerrain& t, float h) noexcept;

struct ValidateReport {
    bool terrain = false;                                 // the world has a terrain block
    std::uint32_t chunks = 0, tiles = 0, paint = 0, holes = 0;  // grid chunks; of them with heights, paint, holes
    std::uint64_t hole_quads = 0;
    std::uint32_t borders_expected = 0, borders_compared = 0, borders_equal = 0;
    std::uint32_t corners_expected = 0, corners_compared = 0, corners_equal = 0;
    std::uint64_t samples_compared = 0, samples_differing = 0, off_grid = 0;  // shared samples; heights between two codes
    float min_height = 0, max_height = 0;
    scene::WorldTerrain block;                            // the world's terrain block
    std::vector<core::Sha256> aprons;                     // per grid chunk (z * count_x + x): apron_digest of its tile's apron and no-collision samples, zero without a tile
    struct TileFiles { core::Sha256 heights, paint, holes, sculpt, cells, blend; };  // each file's SHA-256 (cells: vegetation.cells), zero where it is absent
    std::vector<TileFiles> files;                         // per grid chunk (z * count_x + x)
    std::vector<std::string> errors;                      // each names its chunk, or both chunks of a border, or the four of a corner
    unsigned workers = 0;
    double seconds = 0;
    [[nodiscard]] bool ok() const noexcept { return terrain && errors.empty(); }
};
// What a check keeps of every tile without an error in the file `path`, so the next one reads only the tiles whose `stamps` moved.
struct KeptTiles {
    std::string path;
    std::vector<core::Sha256> stamps;           // per grid chunk, of its directory's files as they are now; zero reads the tile
    const std::atomic<bool>* stop = nullptr;    // set: no further tile is read, the report is not whole and nothing is kept
    std::uint32_t read = 0;                     // out: the tiles read
};
// Reads every grid chunk's tile and compares every shared border sample and four-way corner bit for bit; an error when fewer were
// compared than the grid has. False only when the world does not load; without a terrain block `terrain` stays false.
[[nodiscard]] bool validate_world(const scene::Project& project, std::string_view world, unsigned workers, ValidateReport& out, std::string& error);
// The same over a loaded world document's block and grid, its directory `world_dir` and its name for the messages.
// Every file is checked below `root` at its read when one is given (a project's world), as in the functions below.
void validate_tiles(std::string_view world_dir, std::string_view world, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, unsigned workers, ValidateReport& out, const platform::ResolvedRoot* root = nullptr,
                    KeptTiles* kept = nullptr);
// The report as one line: counts, then the first errors.
[[nodiscard]] std::string summary(const ValidateReport& r);

// The apron (manual 42, "Apron"): the two samples beyond each edge of a tile, copied from its neighbours, so physics decodes and flags
// a border as inside one field. The world edge and a grid chunk without a tile clamp into the tile.
inline constexpr std::uint32_t kApron = 2;
// The samples of a tile its neighbours' aprons and its own clamps read: the three outer columns and rows on each side.
struct TileEdges {
    std::uint32_t samples = 0;
    std::vector<float> cols, rows;  // 6 x samples each, at x (z) = 0, 1, 2, s - 3, s - 2, s - 1
    void read(std::span<const float> heights, std::uint32_t samples);
    [[nodiscard]] float at(std::uint32_t x, std::uint32_t z) const noexcept;  // x or z among the six
};
// The ring of a tile's apron, the (s + 4)^2 grid without the tile in row order; `neighbours` by grid offset at (dz + 1) * 3 + dx + 1,
// null where there is none.
void apron_ring(const TileEdges& own, const TileEdges* const (&neighbours)[9], std::vector<float>& ring);
// The (s + 4)^2 heights: the tile's inside its ring.
void with_apron(std::span<const float> heights, std::uint32_t samples, std::span<const float> ring, std::vector<float>& out);
[[nodiscard]] core::Sha256 apron_digest(std::span<const float> ring);
// The digest the package key holds: apron_digest of the ring, or, when the tile's shape has no-collision samples
// (physics::terrain_no_collision), the SHA-256 of the ring followed by their bits.
[[nodiscard]] core::Sha256 apron_digest(std::span<const float> ring, std::span<const std::uint8_t> no_collision);
// The neighbours' cut quads in the ring beyond a tile's edges (physics::StaticTerrain::apron_holes) from their terrain.holes under
// `chunks_dir`; empty when none of them is cut.
[[nodiscard]] bool apron_holes(std::string_view chunks_dir, const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z, std::uint32_t samples, std::vector<std::uint8_t>& ring, std::string& error, const platform::ResolvedRoot* root = nullptr);
// The world layer of each quad of a tile's height field with its apron ((samples + 2 kApron - 1)^2, row order: physics::StaticTerrain::paint)
// from the tile's surface map with its one-quad ring (surface_quads): the quads beyond the ring take the ring's nearest, a cut quad 0.
void field_paint(std::span<const std::uint8_t> surface, std::uint32_t samples, std::vector<std::uint8_t>& out);
// The same from the tile's and its neighbours' terrain.paint and terrain.holes under `chunks_dir`; empty when none of the nine paints.
[[nodiscard]] bool apron_paint(std::string_view chunks_dir, const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z, std::uint32_t samples, std::vector<std::uint8_t>& out, std::string& error, const platform::ResolvedRoot* root = nullptr);
// The base heights of chunk (x, z) under `chunks_dir` plus its sculpt, with the apron from the neighbours' own; `digest` is apron_digest of
// the ring. A bake passes `bake`, the world's block its sculpted heights round to (compose_heights).
[[nodiscard]] bool apron_heights(std::string_view chunks_dir, const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z, std::span<const float> heights, std::uint32_t samples, std::vector<float>& out,
                                 core::Sha256& digest, std::string& error, const platform::ResolvedRoot* root = nullptr, const scene::WorldTerrain* bake = nullptr);

// What physics makes of the borders: every tile built as its static block would be (16 bits on the world's range, the apron), then
// every shared sample's decoded height compared bit for bit across each border and corner.
struct SeamReport {
    std::uint32_t tiles = 0, borders_expected = 0, borders_compared = 0, borders_equal = 0, corners_expected = 0, corners_compared = 0, corners_equal = 0;
    std::uint64_t samples_compared = 0, samples_differing = 0;
    double max_difference = 0;           // metres, between the two decodes of one sample
    double build_ms = 0;                 // the shapes' build, summed over the workers
    std::vector<std::string> errors;
    unsigned workers = 0;
    double seconds = 0;
    [[nodiscard]] bool ok() const noexcept { return errors.empty() && borders_equal == borders_expected && corners_equal == corners_expected; }
};
[[nodiscard]] bool check_seams(const scene::Project& project, std::string_view world, unsigned workers, SeamReport& out, std::string& error);

enum class TileFormat : std::uint8_t { Raw, Png16 };
struct ImportOptions {
    TileFormat format = TileFormat::Raw;
    std::string ext;                 // the file name after the key; empty: ".r16" for raw, ".png" for png16
    double base = 0, quantum = 0;    // the u16 grid of a world without a terrain block; quantum 0: the block's
    std::uint32_t layers = 0;        // grows the world layer table to this many names
    std::uint32_t samples = 0;       // samples per tile axis of a world without a block when a raw tile's size fits several; 0: the size's
    unsigned workers = 0;
};
struct TileReport {
    std::uint32_t tiles = 0, absent = 0, paint = 0, holes = 0;
    std::uint64_t hole_quads = 0, bytes = 0, off_grid = 0;
    unsigned workers = 0;
    double seconds = 0;
};
// Writes terrain.heights, terrain.paint and terrain.holes of every grid chunk with a tile `folder/<key><ext>` (layouts: manual 42,
// "Tiles"); a chunk's paint and holes follow its tile, its sculpt layer goes, and the world block takes the samples, the grid and the layer count.
[[nodiscard]] bool import_tiles(const scene::Project& project, std::string_view world, std::string_view folder, const ImportOptions& options, TileReport& out, std::string& error);
// Writes every grid chunk's tile in `format` under `folder`, the inverse of import_tiles.
[[nodiscard]] bool export_tiles(const scene::Project& project, std::string_view world, std::string_view folder, TileFormat format, unsigned workers, TileReport& out, std::string& error);

// `jage terrain render` lives in the renderer twin (jage_terrain_render), which sets it at static initialisation; the server has none.
using RenderCommand = int (*)(std::span<const std::string_view> args);
void set_render_command(RenderCommand command) noexcept;

// The surface map with its one-quad apron (manual 42, "Material"): per quad its world layer or kCutQuad.
inline constexpr std::uint8_t kCutQuad = 255;  // world layers are 0 to 254
struct TileSurface { bool present = false; std::span<const std::uint8_t> paint, cut; std::span<const std::uint16_t> blend = {}; };

using SurfaceNeighbours = std::array<TileSurface, 8>;  // -x, +x, -z, +z, then (-x,-z), (+x,-z), (-x,+z), (+x,+z)

// (quads + 2)^2 into `out`; an absent neighbour's quad takes the first present of its eight neighbours, so all tiles agree.
[[nodiscard]] bool surface_quads(const TileSurface& own, const SurfaceNeighbours& neighbours, std::uint32_t quads, std::vector<std::uint8_t>& out, std::string& error);
// The second layers and shares of the same quads (terrain.blend's words, 0 where cut); empty when neither the tile nor a neighbour has one.
[[nodiscard]] bool surface_blend(const TileSurface& own, const SurfaceNeighbours& neighbours, std::uint32_t quads, std::vector<std::uint16_t>& out, std::string& error);

}  // namespace jage::terrain

JAGE_FP_STRICT_END
