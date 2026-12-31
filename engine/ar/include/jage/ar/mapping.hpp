#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ar/route.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Mapping (manual 40, "Mapping"): a marker map from recorded mapping passes, and the check of a map against a pass.
namespace jage::ar {

// What map build and map check read of a recording: per frame time, tracking, sensor pose and intrinsics; and the detections.
struct MappingFrame {
    std::int64_t timestamp_ns = 0;
    Pose sensor{};
    Intrinsics intrinsics{};
    bool tracking = false;  // tracking, with a sensor pose and intrinsics
};
struct MappingPass {
    std::string name;
    std::vector<MappingFrame> frames;  // in the recording's order
    std::vector<Detection> detections;
};
[[nodiscard]] MappingPass mapping_pass(const Recording& recording, std::string name = {});
// Streams the file: a long ride never sits decoded in memory.
Status read_mapping_pass(std::string_view path, MappingPass& out, std::string& error);

struct MappingOptions {
    float size = 0.15f;                   // the black square's edge of every id the sizes list does not name
    std::vector<MarkerPlacement> sizes;   // per id; only id and size are read
    float drift = 0.01f;                  // ARCore's drift between two visits, metres per metre of camera travel
    float yaw_rate_deg = 0.05f;           // the prior on a segment's yaw drift, degrees per second
    float min_edge_px = 16;               // sightings with a shorter edge are left out
    std::uint32_t min_frames = 5;         // a visit needs this many sightings
    float visit_gap_s = 2;                // sightings of one id further apart in time start a new visit
    float duplicate_m = 0.3f;             // two visits of one id in one segment further apart than this plus the drift between them: two prints
    float outlier_m = 0.1f;               // a graph edge or a check visit off by more than this and 4 sigmas is left out
    float outlier_deg = 5;                // a check visit turned against its map yaw by more than this and 4 sigmas is a moved marker
    bool refine = true;                   // the last step: each marker against the corners of all its sightings
    const MarkerMap* frame = nullptr;     // the result in this map's route frame: the markers it shares are priors at their sigmas
};

struct MapIssue {
    enum class Kind : std::uint8_t { Duplicate, Moved, Inconsistent, Unknown, Unseen, Unconnected };
    Kind kind = Kind::Moved;
    std::uint32_t id = 0, other = 0;  // other: the marker at the edge's other end (Inconsistent)
    double metres = 0, degrees = 0;   // the size of the disagreement; Duplicate: the distance between the prints
    Vec3 at{}, second{};              // where it was seen in the route frame (Duplicate: both prints; a segment never placed: its AR world)
    std::string pass;
};
[[nodiscard]] std::string_view issue_name(MapIssue::Kind kind) noexcept;

struct MapBuildResult {
    MarkerMap map;
    std::vector<MapIssue> issues;     // markers left out and edges that disagreed
    std::uint32_t passes = 0, segments = 0, visits = 0, sightings = 0, edges = 0, edges_removed = 0;
    double edge_rms = 0;              // the graph's edge residuals in sigmas
    double corner_rms_px = 0;         // the corners under the final map, pixels at 1080 lines
    std::int64_t visits_ns = 0, graph_ns = 0, refine_ns = 0;
    std::uint64_t matrix_bytes = 0;   // the graph's normal matrices
};
inline constexpr std::size_t kMaxMapMarkers = 1024;  // distinct ids one build maps at most
// R is the first pass's AR world at its first visit, or options.frame's route frame; at most kMaxMapMarkers ids.
Status build_marker_map(std::span<const MappingPass> passes, const MappingOptions& options, MapBuildResult& out, std::string& error);

struct MapCheckResult {
    std::vector<MapIssue> issues;     // duplicates, moved markers, ids not in the map, map markers not seen
    std::uint32_t visits = 0, markers_seen = 0;
    Quantiles agreement_m;            // the visits that agree: how far each is from where the map and the smoothed alignment put it
};
// Each pass is aligned to the map by a drift chain per tracking segment; a visit the chain cannot explain is a moved marker.
Status check_marker_map(const MarkerMap& map, std::span<const MappingPass> passes, const MappingOptions& options, MapCheckResult& out, std::string& error);

// A built map against the truth: positions after the best 4-DoF fit, and pairs of markers within near metres (a station) against pairs further apart.
struct MapAccuracy {
    std::uint32_t markers = 0;        // in both maps
    Quantiles position_cm, yaw_deg;   // per marker after the fit
    Quantiles pair_cm, pair_deg;      // pairs within near: the error of their relative pose
    Quantiles far_cm_per_m;           // pairs further apart: the error of their distance vector over the distance
    Alignment fit{};                  // truth into the built map
};
[[nodiscard]] MapAccuracy compare_maps(const MarkerMap& built, const MarkerMap& truth, float near_m = 2);
// The best 4-DoF alignment moving the points from onto the points to (least squares).
[[nodiscard]] Alignment fit_alignment(std::span<const Vec3> from, std::span<const Vec3> to) noexcept;

}  // namespace jage::ar

JAGE_FP_STRICT_END
