#pragma once
#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/scene/document.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The far terrain of a world, terrain.jagefar beside its index (manual 41, "Far terrain"): every 16th tile sample's world code and the
// paint under it, in far tiles of 513 x 513 samples, which the client draws beyond its streamed chunks.
namespace jage::platform { class ResolvedRoot; }

namespace jage::streaming {

inline constexpr std::uint32_t kFarStride = 16;    // tile samples between far samples
inline constexpr std::uint32_t kFarSamples = 513;  // per far tile axis: a far tile spans 512 * 16 tile samples
inline constexpr char kFarMagic[8] = {'J', 'A', 'G', 'E', 'F', 'A', 'R', 0};
inline constexpr std::uint32_t kFarVersion = 1;
inline constexpr std::string_view kFarTerrainFile = "terrain.jagefar";

struct FarTerrainHead {
    char magic[8] = {'J', 'A', 'G', 'E', 'F', 'A', 'R', 0};
    std::uint32_t version = kFarVersion, samples = kFarSamples, stride = kFarStride, count_x = 0, count_z = 0;
    std::uint32_t tile_samples = 0;  // the world's tile samples per axis
    std::uint32_t layers = 0;        // the world layer table's size
    std::uint32_t zero = 0;
    double origin_x = 0, origin_z = 0, cell = 0, base = 0, quantum = 0;  // the grid's corner, a far tile's size in metres, the world's u16 grid
    std::uint8_t digest[32]{};       // far_terrain_digest: equal digests, equal files
};
static_assert(sizeof(FarTerrainHead) == 112);

// Views into the file's bytes, per far tile at z * count_x + x: (samples + 2)^2 codes with a one-sample apron and (samples + 1)^2
// world layers with a one-quad apron, rows along +z.
struct FarTerrain {
    FarTerrainHead head;
    std::vector<std::span<const std::uint16_t>> codes;
    std::vector<std::span<const std::uint8_t>> quads;
};
// Checks the head, the size and every layer index; `bytes` start on 8 bytes and outlive `out`.
[[nodiscard]] bool read_far_terrain(std::span<const std::uint8_t> bytes, FarTerrain& out, std::string& error);

// The file's digest: its layout, the grid, the terrain block and every chunk's terrain.heights, terrain.sculpt and terrain.paint digests.
[[nodiscard]] core::Sha256 far_terrain_digest(const scene::WorldGrid& grid, const terrain::ValidateReport& terrain);
// The file as it was and each chunk's far_tile_digest then: a bake reads only the tiles that carry another one now. `stop`, once set,
// ends the bake with the error "stopped".
struct FarTerrainBefore {
    const FarTerrain* file = nullptr;
    std::span<const core::Sha256> tiles;
    const std::atomic<bool>* stop = nullptr;
};
// The file from the tiles under `chunks_dir` (the world's chunks/) that `terrain` validated, on `workers` threads (0: every one); each
// tile file is checked below `root` at its read when one is given (a project's world).
[[nodiscard]] bool bake_far_terrain(std::string_view chunks_dir, const scene::WorldGrid& grid, const terrain::ValidateReport& terrain, unsigned workers, std::vector<std::uint8_t>& out,
                                    std::string& error, const platform::ResolvedRoot* root = nullptr, const FarTerrainBefore* before = nullptr, std::uint32_t* read = nullptr);

struct FarTerrainResult {
    bool terrain = false, baked = false, reused = false;
    std::uint32_t read = 0;      // the world's tiles a bake read
    std::uint32_t tiles = 0;     // far tiles
    std::uint64_t bytes = 0;
    double seconds = 0;
};
// Writes `path` when the file there carries another digest (`reused` otherwise); a world without terrain removes it. `tiles_path` keeps
// the chunks' digests for the next bake, none when empty.
[[nodiscard]] bool write_far_terrain(std::string_view chunks_dir, const scene::WorldGrid& grid, const terrain::ValidateReport& terrain, std::string_view path, unsigned workers,
                                     FarTerrainResult& out, std::string& error, const platform::ResolvedRoot* root = nullptr, const std::string& tiles_path = {},
                                     const std::atomic<bool>* stop = nullptr);

}  // namespace jage::streaming

JAGE_FP_STRICT_END
