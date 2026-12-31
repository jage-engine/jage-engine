#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ar/markers.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Marker map and localisation (manual 40, "Marker map and localisation"): a 4-DoF solve of the route frame's alignment into the AR world,
// the ambiguity rule, one anchor per marker, and the ArRoute entity that places content authored in the route frame.
namespace jage::ar {

// A marker of the map: id, the black square's edge in metres, its pose in the route frame (+y against gravity) and how well that is known
// (the solve weighs each sighting by it).
struct MapMarker {
    std::uint32_t id = 0;
    float size = 0.15f;
    Pose pose{};
    float sigma_position = 0.02f;  // metres
    float sigma_yaw = 1;           // degrees
};
struct MarkerMap {
    std::vector<MapMarker> markers;  // sorted by id, ids unique
    [[nodiscard]] const MapMarker* find(std::uint32_t id) const noexcept JAGE_LIFETIMEBOUND;
};
// <route>.markermap.json: {"markers": [{"id", "size", "position", "rotation", "sigma_position", "sigma_yaw"}]}; a ride's marker list reads as a map.
[[nodiscard]] std::string marker_map_json(const MarkerMap& map);
Status parse_marker_map(std::string_view json, MarkerMap& out, std::string& error);
// A marker rotation a map accepts: a quaternion whose norm lies within 1e-3 of 1.
[[nodiscard]] bool unit_rotation(const Quat& q) noexcept;
Status read_marker_map(std::string_view path, MarkerMap& out, std::string& error);

// The route frame into the AR world: a turn by yaw about +y (gravity is -y in both), then a shift.
struct Alignment {
    double yaw = 0;  // radians
    double x = 0, y = 0, z = 0;
};
[[nodiscard]] Pose alignment_pose(const Alignment& a) noexcept;
[[nodiscard]] Alignment alignment_of(const Pose& p) noexcept;  // the yaw of the pose's rotation, its tilt dropped

// A map marker's corners in one frame's image, with the frame's sensor pose and the intrinsics of that image.
struct Sighting {
    MapMarker marker;
    Vec2 corners[4]{};  // AprilTag's order: bottom-left, bottom-right, top-right, top-left seen from the front
    Pose sensor{};
    Intrinsics intrinsics{};
};
struct AlignmentFit {
    Alignment alignment{};
    double sse = 0;        // the corners' squared reprojection error in pixels of a 1080-line image
    double rms_px = 0;     // its root mean square per coordinate
    double yaw_sigma = 0;  // radians: the yaw's spread from the normal matrix at that RMS (0.3 px at the least)
    std::uint32_t iterations = 0;
    bool ok = false;
};
// Gauss-Newton with Levenberg damping and Huber weights over the corners of every sighting, from a start; 4 parameters. With prior_yaw_sigma
// (radians) the start's yaw is a prior of that spread against 0.5 px corners, which keeps a localised route on its branch.
[[nodiscard]] AlignmentFit refine_alignment(std::span<const Sighting> sightings, const Alignment& start, std::uint32_t max_iterations = 12, double prior_yaw_sigma = 0) noexcept;
// The minima of the corner error over yaw (2 degree scan, the shift solved linearly per step), each refined, best first: the planar
// ambiguity's branches that keep the map's tilt are two such minima.
std::uint32_t alignment_branches(std::span<const Sighting> sightings, std::span<AlignmentFit> out) noexcept;

struct RouteOptions {
    float ambiguity_ratio = 3;    // a first localisation commits when the second branch's error is this many times the best's
    float commit_yaw_deg = 3;     // and the best branch's yaw spread is at most this
    float accept_px = 6;          // a measurement whose corner RMS (pixels at 1080 lines) is above this is rejected
    float prior_yaw_deg = 2;      // localised: the held yaw is a prior of this spread for each frame's solve
    std::uint32_t window = 10;    // searching: frames of sightings solved together (at most 1 s), related by the AR poses
    std::uint32_t search_after = 15;  // localised: rejected measurements in a row before the route searches again (and hides)
    // Steadiness (manual 40): a one-euro filter on the alignment at each measurement; two disagreeing measurements in a row snap it
    bool filter = true;
    float min_cutoff_hz = 2;          // the shift's cutoff at rest
    float beta = 5;                   // its growth per metre per second of the alignment's change
    float yaw_min_cutoff_hz = 0.5f;   // the yaw's cutoff at rest
    float yaw_beta = 1.0f;            // its growth per radian per second
    float derivative_cutoff_hz = 1;
    float snap_px = 8;                // disagreeing: the held alignment misses the corners by more than this (1080 lines) and 3 times its usual miss
    std::int64_t snap_window_ns = 200000000;  // the second disagreement within this snaps
    bool hide_while_not_tracking = true;
    bool anchors = true;          // one session anchor per measured marker holds the alignment between measurements
};
enum class RouteState : std::uint8_t { Searching = 0, Localised = 1 };

// One measurement of the alignment from the sightings of one frame.
struct RouteMeasurement {
    std::int64_t timestamp_ns = 0;  // the frame whose image the corners are in
    Alignment alignment{};          // as measured, in the AR world of that frame
    double rms_px = 0;
    double yaw_sigma = 0;           // radians
    std::uint32_t markers = 0;      // map markers seen
    bool accepted = false;
    bool acquired = false;          // the first localisation, or one after the prior failed
    double residual_px = 0;         // the corners' RMS under the alignment held before this measurement
    double correction_m = 0;        // how far this measurement moved its markers against the held alignment
    double travel_m = 0;            // the camera's path since the accepted measurement before
    bool held_back = false;         // disagreed with the held alignment and was not blended
    bool snapped = false;           // the second disagreement in a row: the alignment snapped to it
    bool new_markers = false;       // none of its markers was in the accepted measurement before
    std::int64_t delivered_ns = 0;  // the frame shown in the step that delivered it
};
struct RouteStats {
    std::uint64_t measurements = 0, rejected = 0, acquisitions = 0, ambiguous = 0;  // ambiguous: searching frames whose branches did not decide
    std::uint64_t searches = 0;    // times a localised route went back to searching
    std::uint64_t snaps = 0, held_back = 0, blends = 0;
    std::int64_t filter_ns = 0, filter_max_ns = 0;  // the filter and snap step per accepted measurement, summed and the largest
    std::uint64_t filters = 0;
    double lag_sum_ms = 0, lag_max_ms = 0, yaw_lag_sum_ms = 0;  // a ramp's lag behind the filter, 1/(2 pi cutoff), per blended measurement
    std::uint64_t unmatched = 0;   // frames of observations left out: a tracking frame without a sensor pose, or one older than the 64-frame ring
    std::uint64_t doubled = 0;     // markers left out of a frame because their id was seen twice in its image
    std::uint64_t restarts = 0;    // frame times went back (a looped replay): the localiser started over
    std::int64_t first_observation_ns = -1, first_visible_ns = -1;  // the frame times of the step with the first map marker delivered and the first shown
    std::uint32_t anchors = 0;
    std::int64_t solve_ns = 0, solve_max_ns = 0;  // the localiser's time over frames with sightings, summed and the largest
    std::uint64_t solves = 0;
};

class RouteLocaliser {
public:
    RouteLocaliser();
    ~RouteLocaliser();
    RouteLocaliser(const RouteLocaliser&) = delete;
    RouteLocaliser& operator=(const RouteLocaliser&) = delete;

    void configure(MarkerMap map, const RouteOptions& options);
    // Removes its anchors from the session and starts searching again.
    void reset(Session* session);
    // Once per step after the session's and the tracker's update, with the observations that update delivered.
    void update(Session& session, std::span<const Observation> observations);
    [[nodiscard]] RouteState state() const noexcept;
    [[nodiscard]] bool visible() const noexcept;  // localised, and the camera tracks unless hide_while_not_tracking is off
    [[nodiscard]] const Pose& pose() const noexcept JAGE_LIFETIMEBOUND;  // the alignment content is placed with in this step
    [[nodiscard]] const Pose& predicted() const noexcept JAGE_LIFETIMEBOUND;  // the alignment of this step before its measurements: what a detection of this frame is compared with
    [[nodiscard]] std::span<const RouteMeasurement> measurements() const noexcept JAGE_LIFETIMEBOUND;  // of the last update
    [[nodiscard]] const RouteStats& stats() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const MarkerMap& map() const noexcept JAGE_LIFETIMEBOUND;
    // Shown: the map's markers within range metres of the frame's camera, their corners placed with the alignment, nearest first.
    void expected_markers(const Frame& frame, float range, std::vector<PredictedMarker>& out) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// A recording replayed through the marker tracker and the localiser at 60 Hz on a clock of its own (jage ar route, the tests): deterministic.
struct RouteReplayOptions {
    std::string recording;
    std::shared_ptr<const Recording> data;  // taken before the file
    MarkerMap map;
    RouteOptions route{};
    std::vector<MarkerPlacement> oracle;    // not empty: the oracle detector over this list, else the recording's detections
    float oracle_ns_per_pixel = 0;
    std::uint32_t laps = 1;                 // the recording looped this many times, its frame times starting over each lap (jage play --ar-replay)
    std::uint32_t delay_steps = 0;          // the observations reach the localiser this many 60 Hz steps after the tracker delivered them
    bool predict = true;                    // the localised route's map markers get regions in the tracker
};
struct RouteFrame {
    std::uint64_t index = 0;
    std::int64_t timestamp_ns = 0;
    bool tracking = false, localised = false, visible = false;
    std::uint32_t observed = 0;   // map markers among the observations delivered in the step that showed this frame
    std::uint32_t measured = 0;   // accepted measurements in that step
    Pose alignment{};             // as placed at that step
    Pose predicted{};             // the alignment of that step before its measurements
    Pose sensor{};                // the frame's sensor pose and intrinsics
    Intrinsics intrinsics{};
};
struct RouteReplay {
    std::vector<RouteFrame> frames;
    std::vector<RouteMeasurement> measurements;
    std::vector<Detection> detections;  // the map markers' observations as delivered
    RouteStats stats{};
    std::uint64_t hash = 0;  // XXH64 over every frame's state and alignment
};
Status replay_route(const RouteReplayOptions& options, RouteReplay& out, std::string& error);
// Per visible frame of a replay, the worst distance between where it placed route-frame points and where a ride's truth puts them, over the
// points the camera shows within range metres; frames with no such point are left out.
struct PlacementError {
    std::uint64_t frame = 0;
    double metres = 0;
};
[[nodiscard]] std::vector<PlacementError> placement_errors(const RouteReplay& replay, const RideTruth& truth, std::span<const Vec3> points, float range);

// jage ar metrics (manual 40, "Steadiness"): what a replay's content did, against the detected corners and with a ride's truth against it.
struct Quantiles {
    std::uint64_t n = 0;
    double p50 = 0, p95 = 0, rms = 0, max = 0;
};
[[nodiscard]] Quantiles quantiles(std::vector<double> values);
struct ResidualBand {
    double low_hz = 0, high_hz = 0;
    double rms = 0;  // pixels at 1080 lines
    std::uint64_t chunks = 0;
};
struct RouteMetrics {
    std::uint64_t frames = 0, visible = 0, visible_untracked = 0, snaps = 0, held_back = 0;
    double first_observation_ms = -1, content_ms = -1, time_to_content_ms = -1;  // from the recording's first frame
    double oracle_entry_ms = -1, time_to_first_detection_ms = -1;               // truth: a map marker fully in view with a 16 px edge
    Quantiles jitter_px;            // the content's move against the picture from one shown frame to the next, 1080 lines (see manual 40)
    Quantiles corner_residual_px;   // the placed alignment against the detected corners of the map markers
    Quantiles content_residual_px;  // truth: the worst station in view within range, placed against true, pixels
    Quantiles station_error_cm;     // truth: the same in centimetres
    std::vector<ResidualBand> bands;  // the content residual (without truth the corner residual) per band, 256-frame Hann chunks
    Quantiles drift_cm_per_m;       // the correction at a station reached (no marker of the measurement before, 1 m or more of travel) over that travel
    std::vector<double> replacement_ms;  // from the image of the first disagreeing measurement to the step that delivered the snap
    std::vector<std::uint32_t> replacement_detections;  // measurements from the first disagreement to the snap, rejected ones included
};
struct RouteMetricsOptions {
    std::vector<Vec3> stations;  // route-frame points of content; the map's markers are added
    float range = 10;
};
[[nodiscard]] RouteMetrics route_metrics(const RouteReplay& replay, const MarkerMap& map, const RideTruth* truth, const RouteMetricsOptions& options);

// The ECS side: an ArRoute entity's Transform is the alignment each step; its children, authored in the route frame, are hidden while the
// route is not localised or the camera does not track.
struct ArRoute {
    schema::StringId map{};               // the marker map (JSON)
    bool hide_while_not_tracking = true;
    float ambiguity_ratio = 3;
    float commit_yaw_deg = 3;
    float prior_yaw_deg = 2;
    float accept_px = 6;
    std::uint32_t window = 10;
    std::uint32_t search_after = 15;
    bool use_anchors = true;
    bool filter = true;                        // the one-euro filter and the snap (manual 40, Steadiness)
    float min_cutoff_hz = 2;
    float beta = 5;
    float yaw_min_cutoff_hz = 0.5f;
    float yaw_beta = 1.0f;
    float snap_px = 8;
    schema::EntityRef track{};                 // an entity with a Spline: the track in the route frame (manual 40, Track and stations)
    float reverse_m = 0.5f;                    // the progress goes back only once the camera is this far behind it
    RouteState state = RouteState::Searching;  // written by the system
    bool visible = false;                      // written by the system
    std::uint64_t measurements = 0;            // written by the system
    std::uint32_t anchors = 0;                 // written by the system
    std::uint64_t snaps = 0;                   // written by the system
    float residual_px = 0;                     // written by the system: the last accepted measurement's corner RMS at 1080 lines
    float progress = 0;                        // written by the system: metres along the track, unwrapped over laps
    bool on_track = false;                     // written by the system: the progress followed the camera at this step
    std::uint32_t lap = 0;                     // written by the system: a closed track's lap
    bool progress_known = false;               // written by the system: the progress followed the camera once; a loaded game resumes from it
    std::uint64_t progress_stamp = 0;          // written by the system each step: a restored world's older stamp makes it take the saved state
};
[[nodiscard]] RouteLocaliser* route_of(ecs::World& world JAGE_LIFETIMEBOUND);  // null while the world has no ArRoute entity with a map

}  // namespace jage::ar

JAGE_SCHEMA_TRAITS_NAMED(jage::ar::ArRoute, "ArRoute");

JAGE_FP_STRICT_END
