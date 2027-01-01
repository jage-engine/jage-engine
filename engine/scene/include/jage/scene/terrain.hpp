#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// A chunk's terrain: terrain.heights, terrain.paint and terrain.holes beside chunk.json (manual 11, "Chunk terrain"; manual 42).
namespace jage::scene {

inline constexpr char kHeightsMagic[8] = {'J', 'A', 'G', 'E', 'H', 'G', 'H', 'T'};
inline constexpr std::uint32_t kHeightsVersion = 1;
inline constexpr std::uint32_t kMinHeightSamples = 4;
inline constexpr std::uint32_t kMaxHeightSamples = 4097;
inline constexpr std::string_view kTerrainFile = "terrain.heights";
inline constexpr std::string_view kPaintFile = "terrain.paint";
inline constexpr std::string_view kHolesFile = "terrain.holes";
inline constexpr std::string_view kBlendFile = "terrain.blend";
inline constexpr std::string_view kVegetationCellsFile = "vegetation.cells";  // the chunk's vegetation cells (manual 48)
inline constexpr std::string_view kSurveyTreesFile = "survey.trees";          // per-chunk tree points from a real-place survey (manual 42)
inline constexpr char kSurveyTreesMagic[8] = {'J', 'A', 'G', 'E', 'T', 'R', 'E', 'E'};
inline constexpr std::uint32_t kSurveyTreesVersion = 1;
inline constexpr std::uint32_t kMaxSurveyTreesPerChunk = 1048576;
inline constexpr std::uint32_t kMaxTerrainLayers = 255;

// Georeferencing metadata for a world built from survey elevation sheets (manual 42).
struct WorldSurvey {
    bool set = false;
    std::uint32_t crs = 0;         // EPSG code of the projected metric coordinate grid
    double origin_east = 0;        // CRS easting mapped to world x = 0
    double origin_north = 0;       // CRS northing mapped to world z = 0 (+X east, +Y up, +Z south)
    double scale = 1.0;            // metres per CRS unit (> 0, finite)
    double convergence = 0.0;      // grid north minus true north in degrees [-180, 180], 0 when unknown
    std::string credit;            // source attribution line for build notices and credits.json checks
    [[nodiscard]] bool valid(std::string& error) const;
    [[nodiscard]] bool operator==(const WorldSurvey&) const = default;
};

// One tree extracted from surface minus ground, stored per chunk in survey.trees (24 bytes LE).
struct SurveyTree {
    float local_x = 0;     // metres east from chunk corner_x, [0, cell]
    float local_z = 0;     // metres south from chunk corner_z, [0, cell]
    float ground = 0;      // ground elevation in metres
    float height = 0;      // tree top minus ground in metres (> 0)
    float crown = 0;       // crown diameter in metres (> 0)
    float confidence = 0;  // classification confidence in [0, 1]
    [[nodiscard]] bool operator==(const SurveyTree&) const = default;
};
static_assert(sizeof(SurveyTree) == 24);

// The world's terrain block in scene.json (manual 42): every grid chunk's tile has `samples` per axis over its cell, its heights
// lie on the world's u16 grid base + code * quantum, and its paint indexes `layers`.
struct WorldTerrain {
    bool set = false;
    std::uint32_t samples = 0;
    double base = 0;                  // metres of code 0
    double quantum = 0;               // metres per code step
    std::vector<std::string> layers;  // the world layer table, at most 255 names
    std::vector<std::uint64_t> layer_materials;  // per entry of layers its physics material asset id, 0 none; at most as many as layers
    WorldSurvey survey;               // optional georeferencing and source credit from a survey import
    [[nodiscard]] bool valid(std::string& error) const;
    [[nodiscard]] bool operator==(const WorldTerrain&) const = default;
};

// 64 bytes, then samples * samples f32 heights at z * samples + x, added to corner y; what physics::StaticTerrain takes.
struct HeightsHead {
    char magic[8] = {'J', 'A', 'G', 'E', 'H', 'G', 'H', 'T'};
    std::uint32_t version = kHeightsVersion;
    std::uint32_t samples = 0;           // per axis
    float spacing = 1;                   // metres between samples
    float friction = 0.5f, restitution = 0;
    std::uint8_t layer = 0, zero = 0;    // physics layer 0 to 15
    std::uint16_t collides_with = 0xFFFF;
    double corner[3]{};                  // world position of sample (0, 0)
    std::uint64_t stable = 0;            // the terrain's stable id, from 2^30 up and unique in its world like an object's
};
static_assert(sizeof(HeightsHead) == 64);

// The file's bytes: `head` with its magic and version set, then the heights.
[[nodiscard]] std::vector<std::uint8_t> heights_bytes(const HeightsHead& head, std::span<const float> heights);
// Checks the head, the size and every height (finite, and never FLT_MAX, physics' no-collision marker); `error` names the first fault.
[[nodiscard]] bool check_heights(std::span<const std::uint8_t> bytes, HeightsHead& head, std::string& error);
// The head alone, as check_heights checks it: magic, version, samples, spacing, friction, restitution, layer, stable id and corner.
[[nodiscard]] bool check_heights_head(const HeightsHead& head, std::string& error);

// terrain.paint and terrain.holes: a 16-byte head (magic, version 1, quads per axis), then one u8 world layer index per quad at
// z * quads + x, or one bit per quad (bit i of byte i / 8 at quad i = z * quads + x, 1 cut). A tile without holes has no holes file.
inline constexpr char kPaintMagic[8] = {'J', 'A', 'G', 'E', 'P', 'A', 'N', 'T'};
inline constexpr char kHolesMagic[8] = {'J', 'A', 'G', 'E', 'H', 'O', 'L', 'E'};
inline constexpr char kBlendMagic[8] = {'J', 'A', 'G', 'E', 'B', 'L', 'N', 'D'};
inline constexpr std::uint32_t kQuadFileVersion = 1;
[[nodiscard]] std::vector<std::uint8_t> paint_bytes(std::uint32_t quads, std::span<const std::uint8_t> indices);
// `layers` 0 skips the index check.
[[nodiscard]] bool check_paint(std::span<const std::uint8_t> bytes, std::uint32_t quads, std::uint32_t layers, std::span<const std::uint8_t>& indices, std::string& error);
// terrain.blend: the same head, then a u16 per quad: the second layer in the low byte, its share in the high one, 510 the whole quad and so
// 255 half of it; 0 without a second layer. A tile without soft borders has no blend file.
[[nodiscard]] std::vector<std::uint8_t> blend_bytes(std::uint32_t quads, std::span<const std::uint16_t> blend);
[[nodiscard]] bool check_blend(std::span<const std::uint8_t> bytes, std::uint32_t quads, std::uint32_t layers, std::vector<std::uint16_t>& blend, std::string& error);
// `cut` one byte per quad, nonzero cut.
[[nodiscard]] std::vector<std::uint8_t> holes_bytes(std::uint32_t quads, std::span<const std::uint8_t> cut);
// Fills `cut` (0 or 1 per quad) and counts the cut quads; a file without a cut quad is refused.
[[nodiscard]] bool check_holes(std::span<const std::uint8_t> bytes, std::uint32_t quads, std::vector<std::uint8_t>& cut, std::uint32_t& count, std::string& error);
// Binary per-chunk tree points table (24-byte header: JAGETREE, u32 version 1, u32 count, u64 zero; then sorted SurveyTree records).
[[nodiscard]] std::vector<std::uint8_t> survey_trees_bytes(std::span<const SurveyTree> trees);
// Validates header, bounds, finite values and sorted order (`cell` <= 0 skips the local_x/local_z cell bound check).
[[nodiscard]] bool check_survey_trees(std::span<const std::uint8_t> bytes, double cell, std::vector<SurveyTree>& out, std::string& error);

}  // namespace jage::scene

JAGE_FP_STRICT_END
