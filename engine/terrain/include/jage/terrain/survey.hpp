#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/core/vec3d.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/terrain.hpp"

JAGE_FP_STRICT_BEGIN

// Real-landscape survey import from GeoTIFF/BigTIFF and XYZ elevation sheets (manual 42).
namespace jage::terrain {

// Survey coordinate conversion: +X east, +Y up, +Z south (right-handed, manual 18).
[[nodiscard]] core::Vec3d survey_to_world(const scene::WorldSurvey& s, double east, double north, double height = 0.0) noexcept;
// Inverse of survey_to_world: returns {east, north, height}.
[[nodiscard]] core::Vec3d world_to_survey(const scene::WorldSurvey& s, double x, double z, double y = 0.0) noexcept;

enum class SurveySheetKind : std::uint8_t { GeoTiff, Xyz };

struct SurveySheetInfo {
    std::string path;
    SurveySheetKind kind = SurveySheetKind::GeoTiff;
    std::uint32_t crs = 0;           // EPSG code, 0 if absent
    bool is_geographic = false;      // true if geographic degrees (e.g. EPSG 4326)
    double pixel_scale_x = 0;        // CRS units per sample along east
    double pixel_scale_y = 0;        // CRS units per sample along north
    double linear_scale = 1.0;       // metres per CRS linear unit
    double min_east = 0, max_east = 0;
    double min_north = 0, max_north = 0;
    std::uint32_t width = 0, height = 0;
    std::uint64_t point_count = 0;
    bool has_nodata = false;
    double nodata = 0;
    std::uint32_t compression = 1;
    std::uint32_t bits_per_sample = 0;
    std::uint32_t sample_format = 0;
    bool tiled = false;
    bool bigtiff = false;
};

struct SurveyGapReport {
    std::uint64_t missing_samples = 0;
    std::uint64_t total_samples = 0;
    double min_east = 0, max_east = 0;
    double min_north = 0, max_north = 0;
    std::vector<std::string> first_chunks;
};

struct SurveyOverlapIssue {
    std::string file_a;
    std::string file_b;
    double max_diff_m = 0;
    std::uint64_t samples = 0;
};

struct SurveyInspectOptions {
    std::vector<std::string> ground_paths;
    std::vector<std::string> surface_paths;
    std::uint32_t crs = 0;            // 0 infers from GeoTIFF sheets
    bool has_origin = false;
    double origin_east = 0, origin_north = 0;
    double size_m = 0;                // inner square side in metres (0 infers from coverage)
    double sample_m = 1.0;            // inner grid spacing in metres
    double ring_m = 0;                // outer margin beyond inner square in metres
    double ring_sample_m = 0;         // coarser sampling spacing for the outer ring in metres
    double convergence_deg = 0.0;     // grid north minus true north in degrees
};

struct SurveyInspectReport {
    std::vector<SurveySheetInfo> ground_sheets;
    std::vector<SurveySheetInfo> surface_sheets;
    std::uint32_t crs = 0;
    double scale = 1.0;
    double convergence = 0.0;
    double cover_min_east = 0, cover_max_east = 0;
    double cover_min_north = 0, cover_max_north = 0;
    double origin_east = 0, origin_north = 0;
    double size_m = 0, ring_m = 0, ring_sample_m = 0, sample_m = 1.0;
    std::uint32_t tile_samples = 0;
    double cell_m = 0;
    std::uint32_t count_x = 0, count_z = 0;
    double min_height = 0, max_height = 0;
    double base = 0, quantum = 0;
    std::uint64_t estimated_bytes = 0;
    std::vector<std::string> warnings;
};

struct SurveyBuilding {
    double x = 0, z = 0;              // world XZ centroid in metres
    double ground = 0;                // ground elevation in metres
    double eaves = 0;                 // eaves height above ground in metres
    double ridge = 0;                 // ridge height above ground in metres
    double area = 0;                  // footprint area in square metres
    double confidence = 0;            // classification confidence in [0, 1]
    std::vector<std::array<double, 2>> outline;  // CCW simplified world XZ polygon
};

struct SurveyTreeSample {
    std::string chunk;
    double x = 0, z = 0;
    double ground = 0, top = 0, height = 0, crown = 0, confidence = 0;
};

using SurveyProgress = std::function<bool(std::string_view step, std::uint64_t at, std::uint64_t of)>;

struct SurveyOptions {
    std::vector<std::string> ground_paths;
    std::vector<std::string> surface_paths;
    std::uint32_t crs = 0;
    bool has_origin = false;
    double origin_east = 0, origin_north = 0;
    double size_m = 0;
    double sample_m = 1.0;
    double ring_m = 0;
    double ring_sample_m = 0;
    double convergence_deg = 0.0;
    std::string credit;
    std::string buildings_out;        // empty -> <world>/survey/buildings.surveybuildings.json
    std::string preview_out;          // empty -> <world>/survey/preview.png
    bool fill_gaps = false;
    unsigned workers = 0;
    SurveyProgress progress;
};

struct SurveyReport {
    std::uint32_t crs = 0;
    double origin_east = 0, origin_north = 0;
    double scale = 1.0;
    double convergence = 0.0;
    std::string credit;
    double sample_m = 1.0;
    std::uint32_t tile_samples = 0;
    double cell_m = 0;
    std::uint32_t count_x = 0, count_z = 0;
    std::uint32_t tiles = 0;
    double base = 0, quantum = 0;
    double min_height = 0, max_height = 0;
    std::uint64_t bytes = 0;
    SurveyGapReport gaps;
    bool gaps_filled = false;
    std::vector<SurveyOverlapIssue> overlaps;
    std::uint64_t tree_count = 0;
    std::uint32_t tree_chunks = 0;
    std::uint64_t tree_bytes = 0;
    std::vector<SurveyTreeSample> tree_samples;  // first sample slice for text/--json reporting
    std::uint64_t building_count = 0;
    std::string buildings_file;
    std::string preview_file;
    double seconds = 0;
    std::uint64_t peak_rss_bytes = 0;
    unsigned workers = 0;
    std::vector<std::string> warnings;
};

// Inspects sheet headers, projections, coverage and estimated world layout without writing files.
[[nodiscard]] bool inspect_survey(const SurveyInspectOptions& options, SurveyInspectReport& out, std::string& error);
// Streams elevation sheets into a world's terrain tiles, survey.trees chunks, buildings JSON and preview PNG.
[[nodiscard]] bool import_survey(const scene::Project& project, std::string_view world, const SurveyOptions& options, SurveyReport& out, std::string& error);

// Serializes and validates the building outlines JSON file (format "jage-survey-buildings", version 1).
[[nodiscard]] bool write_survey_buildings(std::string_view path, const scene::WorldSurvey& survey, std::span<const SurveyBuilding> buildings, std::string& error);
[[nodiscard]] bool read_survey_buildings(std::string_view path, scene::WorldSurvey& survey, std::vector<SurveyBuilding>& buildings, std::string& error);

// Fuzzing entry point for untrusted GeoTIFF/BigTIFF, XYZ and survey.trees inputs (tools/fuzz/terrain_survey.cpp).
void fuzz_survey_input(std::span<const std::uint8_t> bytes);

}  // namespace jage::terrain

JAGE_FP_STRICT_END
