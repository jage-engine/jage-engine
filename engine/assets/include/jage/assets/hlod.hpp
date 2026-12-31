#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/impostor.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Far-field proxies (manual 15, "Far-field proxies"): per XZ cell the static parts merged, simplified and their materials in the vertices.
namespace jage::assets {

struct HlodSettings {
    float cell_size = 256;                  // metres, the side of a cell of the world's XZ grid
    std::uint32_t triangle_budget = 16384;  // per cell
    std::uint32_t samples_per_triangle = 8;  // material samples per source triangle (at least 512, at most 32768 per source)
};
[[nodiscard]] bool valid_hlod_settings(const HlodSettings& s, std::string& error);

// A distinct part a cell merges: its lowest mesh LOD with its surface, and that surface sampled once (sample_surface).
struct HlodSource {
    const ImpostorPart* part = nullptr;
    std::vector<SurfaceSample> samples;
    bool takes_snow = true, takes_rain = true;
};
void prepare_hlod_source(const ImpostorPart& part, const HlodSettings& settings, HlodSource& out);

// One member part of a cell: its source and world matrix (column-major), in the caller's canonical order.
struct HlodInstance {
    std::uint32_t source = 0;
    Mat4 world;
    std::uint32_t layers = 1;
    bool casts = true;            // its renderer casts shadows
    bool receive_shadows = true;  // its renderer receives direct shadows
    bool geometry = true;         // false: a member the proxy hides without drawing it (ShadowsOnly, a finer LOD group level)
};

// A proxy vertex: world position and normal, the material averaged over the source surface that collapsed into it.
struct HlodVertex {
    float position[3] = {0, 0, 0};
    float normal[3] = {0, 1, 0};
    std::uint8_t base_color[4] = {128, 128, 128, 255};  // sRGB; the fourth the shares of its surface the lying snow lies on (the upper four bits) and the rain wets
    float metallic = 0, smoothness = 0.5f, occlusion = 1;
    float emission[3] = {0, 0, 0};  // linear
};

struct HlodProxy {
    std::int32_t cell_x = 0, cell_z = 0;
    float cell_size = 256;
    std::uint32_t triangle_budget = 0;
    core::Sha256 digest;               // the cell's input digest
    std::uint32_t members = 0;         // member parts the runtime hides beyond the switch distance
    std::uint64_t source_triangles = 0;  // of the members' lowest LODs
    std::uint32_t layers = 0;          // the members' layer masks, or-ed
    bool casts = false;                // a member casts shadows
    bool receive_shadows = true;       // false when every drawn member has receive_shadows false
    float bounds_min[3] = {0, 0, 0}, bounds_max[3] = {0, 0, 0};
    float max_error = 0;               // metres the simplification moved a source vertex at most
    bool has_frame = false;             // runtime metadata from the index, not part of a cell file
    double frame_ecef[3]{};             // the SceneOrigin frame in which the proxy was baked
    std::vector<HlodVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<std::uint64_t> member_ids;  // the members' entity stable ids, ascending: the runtime finds its members by them
};

// The cell of a world position, floor of the position over the cell size; the bake's rule.
void hlod_cell_of(double x, double z, float cell_size, std::int32_t& cell_x, std::int32_t& cell_z) noexcept;
// "c<x>_<z>.jagehlod", the file of a cell in a scene's hlod folder.
[[nodiscard]] std::string hlod_cell_file(std::int32_t cell_x, std::int32_t cell_z);

// Bakes one cell; false with `error` when an instance names no source.
[[nodiscard]] bool bake_hlod_cell(std::span<const HlodSource> sources, std::span<const HlodInstance> instances, std::int32_t cell_x, std::int32_t cell_z, const HlodSettings& settings, const core::Sha256& digest, HlodProxy& out, std::string& error);

// "JAGEHLD1" (manual 15): header, vertices, indices, member ids; byte-identical for identical bakes, every count and index checked on read.
constexpr std::uint32_t kHlodBakeVersion = 5;  // bumped when the baked bytes change: every digest changes with it
constexpr std::size_t kHlodVertexBytes = 52;
[[nodiscard]] std::vector<std::uint8_t> serialize_hlod(const HlodProxy& proxy);
[[nodiscard]] bool deserialize_hlod(std::span<const std::uint8_t> bytes, HlodProxy& out, std::string& error);
// The triangles deserialize_hlod accepts: a whole triangle list whose every index names one of `vertices`.
[[nodiscard]] bool hlod_triangles_valid(std::span<const std::uint32_t> indices, std::size_t vertices) noexcept;
// The header's digest alone (the incremental bake's check); false for a file that is no proxy of this version.
[[nodiscard]] bool hlod_digest(std::span<const std::uint8_t> bytes, core::Sha256& out);

// The scene's index (hlod/index.json): settings and per cell its file, digest, counts and bounds, cells ordered by x then z.
struct HlodIndexCell {
    std::int32_t x = 0, z = 0;
    std::string file;
    core::Sha256 digest;
    std::uint32_t members = 0, triangles = 0;
    float bounds_min[3] = {0, 0, 0}, bounds_max[3] = {0, 0, 0};
};
struct HlodIndex {
    HlodSettings settings;
    std::vector<HlodIndexCell> cells;
    bool has_frame = false;
    double frame_ecef[3]{};
    bool has_chunk = false;  // a world chunk's bake: "chunk", the SHA-256 of the chunk directory it was baked from
    core::Sha256 chunk;
    bool has_sources = false;          // a world chunk's bake: "sources", the assets below assets/ whose data its cells carry, sorted
    std::vector<std::string> sources;
};
constexpr std::uint32_t kHlodIndexVersion = 1;
[[nodiscard]] core::json::Value hlod_index_json(const HlodIndex& index);
[[nodiscard]] bool parse_hlod_index(const core::json::Value& v, HlodIndex& out, std::string& error);

}  // namespace jage::assets

JAGE_FP_STRICT_END
