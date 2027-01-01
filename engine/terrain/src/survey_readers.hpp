#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/platform/file.hpp"
#include "jage/terrain/survey.hpp"

JAGE_FP_STRICT_BEGIN

// Internal streaming readers for GeoTIFF/BigTIFF and XYZ elevation sheets.
namespace jage::terrain::detail {

inline constexpr std::uint32_t kMaxSurveyImageSide = 131072;
inline constexpr std::uint32_t kMaxSurveyTileSide = 16384;
inline constexpr std::uint32_t kMaxSurveyIfdEntries = 4096;
inline constexpr std::uint32_t kMaxSurveyIfdChain = 64;
inline constexpr std::uint32_t kMaxSurveyChunks = 16777216;
inline constexpr std::uint64_t kMaxSurveyChunkBytes = 64ull * 1024ull * 1024ull;
inline constexpr std::size_t kMaxXyzLineBytes = 4096;
inline constexpr std::uint64_t kMaxXyzFileBytes = 16ull * 1024ull * 1024ull * 1024ull;
inline constexpr std::size_t kMaxXyzColumns = 16;

// Per-worker LRU cache of decoded GeoTIFF strips/tiles; keeps GeoTiffSheet immutable across threads.
struct GeoTiffWorkerCache {
    static constexpr std::size_t kSlots = 8;
    struct Slot {
        const void* owner = nullptr;
        std::uint64_t chunk_index = ~std::uint64_t{0};
        std::uint64_t tick = 0;
        std::uint32_t rows = 0;
        std::vector<float> samples;
    };
    std::array<Slot, kSlots> slots{};
    std::uint64_t clock = 0;
    std::vector<std::uint8_t> scratch;
};

class GeoTiffSheet {
public:
    [[nodiscard]] bool open_file(std::string_view path, std::string& error);
    [[nodiscard]] bool open_memory(std::span<const std::uint8_t> bytes, std::string_view label, std::string& error);
    [[nodiscard]] const SurveySheetInfo& info() const noexcept { return info_; }
    [[nodiscard]] bool covers_crs(double east, double north) const noexcept;
    // Converts CRS (east, north) to continuous raster pixel-center coordinates (px, py) where sample (c, r) sits at (c, r).
    void crs_to_pixel(double east, double north, double& px, double& py) const noexcept;
    void pixel_to_crs(double px, double py, double& east, double& north) const noexcept;
    // Decodes a single pixel (returns NaN for out-of-bounds or nodata; false only on corrupt compressed chunk).
    [[nodiscard]] bool sample_pixel(std::int64_t cx, std::int64_t cy, GeoTiffWorkerCache& cache, double& out, std::string& error) const;
    // Ridge-preserving sample at CRS (east, north) for output spacing `out_step_crs` (NaN if absent).
    [[nodiscard]] bool sample_crs(double east, double north, double out_step_crs, GeoTiffWorkerCache& cache, double& out, std::string& error) const;
    // Scans min/max finite heights over the CRS rectangle by streaming chunks and unloading pages.
    [[nodiscard]] bool scan_range(double min_e, double max_e, double min_n, double max_n, double& min_h, double& max_h, std::uint64_t& valid_count, std::string& error) const;
    // Releases mapped OS pages for consumed strips/tiles.
    void unload_pages() const noexcept;

private:
    [[nodiscard]] bool parse(std::span<const std::uint8_t> bytes, std::string_view label, std::string& error);
    [[nodiscard]] bool decode_chunk(std::uint64_t idx, GeoTiffWorkerCache& cache, const float*& samples, std::uint32_t& rows, std::string& error) const;

    platform::MappedFile mapped_;
    std::span<const std::uint8_t> mem_;
    SurveySheetInfo info_;
    bool big_endian_ = false;
    bool pixel_is_point_ = false;
    std::uint32_t chunk_w_ = 0, chunk_h_ = 0, chunks_across_ = 0, chunks_down_ = 0;
    std::uint32_t predictor_ = 1;
    std::vector<std::uint64_t> offsets_;
    std::vector<std::uint64_t> counts_;
    // Forward affine: east = a00*c + a01*r + t0, north = a10*c + a11*r + t1 (c, r are raster pixel indices).
    double a00_ = 1, a01_ = 0, t0_ = 0;
    double a10_ = 0, a11_ = -1, t1_ = 0;
    double inv00_ = 1, inv01_ = 0, inv10_ = 0, inv11_ = -1;
};

// Streaming XYZ elevation list reader; supports gridded and scattered point lists.
class XyzSheet {
public:
    [[nodiscard]] bool open_file(std::string_view path, std::string& error);
    [[nodiscard]] bool open_memory(std::span<const std::uint8_t> bytes, std::string_view label, std::string& error);
    [[nodiscard]] const SurveySheetInfo& info() const noexcept { return info_; }
    [[nodiscard]] bool covers_crs(double east, double north) const noexcept;
    [[nodiscard]] bool scan_range(double min_e, double max_e, double min_n, double max_n, double& min_h, double& max_h, std::uint64_t& valid_count, std::string& error) const;
    // Streams points overlapping the CRS band into a local gridded buffer (nan where absent) for one chunk row.
    [[nodiscard]] bool rasterize_band(double min_e, double max_e, double min_n, double max_n,
                                      std::uint32_t grid_w, std::uint32_t grid_h, double origin_e, double origin_n, double step_e, double step_n,
                                      std::vector<float>& band_out, std::string& error) const;
    void unload_pages() const noexcept;

private:
    [[nodiscard]] bool scan_stream(std::span<const std::uint8_t> bytes, std::string_view label, std::string& error);

    platform::MappedFile mapped_;
    std::span<const std::uint8_t> mem_;
    SurveySheetInfo info_;
    double min_h_ = 0, max_h_ = 0;
};

struct LoadedSheet {
    SurveySheetKind kind = SurveySheetKind::GeoTiff;
    std::unique_ptr<GeoTiffSheet> tiff;
    std::unique_ptr<XyzSheet> xyz;
    [[nodiscard]] const SurveySheetInfo& info() const noexcept { return kind == SurveySheetKind::GeoTiff ? tiff->info() : xyz->info(); }
    [[nodiscard]] double spacing_m() const noexcept {
        const SurveySheetInfo& i = info();
        const double sx = i.pixel_scale_x * i.linear_scale, sy = i.pixel_scale_y * i.linear_scale;
        return sx > 0 && sy > 0 ? (sx < sy ? sx : sy) : (sx > 0 ? sx : sy > 0 ? sy : 1.0);
    }
};

// Expands files and folders into a sorted, unique list of .tif/.tiff/.xyz sheet paths.
[[nodiscard]] bool expand_survey_paths(std::span<const std::string> raw_paths, std::vector<std::string>& out, std::string& error);

// Extracts buildings and trees from a chunk-row CHM (surface - ground) strip with border halo.
struct FeatureBandInput {
    std::span<const float> chm;       // (win_h * win_w), NaN where absent
    std::span<const float> ground;    // (win_h * win_w), NaN where absent
    std::uint32_t win_w = 0, win_h = 0;
    double win_x0 = 0, win_z0 = 0;    // world XZ of (0, 0) in the window
    double sample_m = 1.0;
    double own_x0 = 0, own_x1 = 0;    // chunk ownership [own_x0, own_x1) (inclusive at world edge)
    double own_z0 = 0, own_z1 = 0;
    bool edge_x_max = false;
    bool edge_z_max = false;
    double chunk_x0 = 0, chunk_z0 = 0;  // chunk corner for SurveyTree local_x/local_z
};

void extract_chunk_features(const FeatureBandInput& in, std::vector<scene::SurveyTree>& trees_out, std::vector<SurveyBuilding>& buildings_out);

}  // namespace jage::terrain::detail

JAGE_FP_STRICT_END
