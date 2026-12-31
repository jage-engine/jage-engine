#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ar/ar.hpp"
#include "jage/ar/detector.h"
#include "jage/ar/ride.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Marker detection (manual 40, "Marker detection"): one detector thread behind a two-slot handover, regions around tracked markers,
// whole-image scans paced by a detector-time budget, observations into the capture and a queue the game reads.
namespace jage::ar {

// An app's detector behind the C contract of jage/ar/detector.h; detect null: the session's recorded detections are replayed instead.
struct DetectorFunctions {
    JageArDetectorOpen open = nullptr;
    JageArDetectorDetect detect = nullptr;
    JageArDetectorClose close = nullptr;
    void* user = nullptr;
    std::string name;
};
// The app's library by name (the player's native library rule) with its three exports.
Status load_detector(std::string_view library, DetectorFunctions& out, std::string& error);

// The stand-in detector: the markers of a list projected with each image's pose (ground truth, no pixels decoded), found when the black square
// lies inside the region with its shortest edge at min_edge pixels or more; its cost is ns_per_pixel of the region, spun or added to clock.
struct OracleOptions {
    std::vector<MarkerPlacement> markers;
    float min_edge = 16;
    double ns_per_pixel = 0;
    std::atomic<std::int64_t>* clock = nullptr;  // a test's clock: the cost advances it instead of spinning
};
// The functions of the oracle over options the caller keeps alive while a tracker uses them.
[[nodiscard]] DetectorFunctions oracle_detector(OracleOptions& options);
// Where a listed marker's black square lies in a frame's image (its sensor pose and intrinsics), with the shortest edge; false when the frame has
// no sensor pose, the print faces away or a corner is behind the camera.
bool marker_in_frame(const MarkerPlacement& marker, const Frame& frame, Vec2 (&corners)[4], float& shortest_edge) noexcept;

struct TrackerOptions {
    float budget = 0.35f;                 // the detector thread's busy share of one core that scans may use
    float max_scan_hz = 30;               // whole-image scans per second at most while no marker is tracked
    float tracked_scan_hz = 10;           // and while one or more is
    float region_scale = 3;               // a region's side: this times the marker's extent in the image
    std::uint32_t region_margin = 24;     // pixels around the predicted marker at the least
    std::uint32_t max_regions = 8;
    std::uint32_t lost_after = 10;        // regions without the marker before it is no longer tracked
    std::uint32_t legacy_period_ms = 0;   // > 0: the earlier app's schedule, one scan at most every period and one in flight, no regions
    float min_margin = 0;                 // a scan's marker below this decision margin is dropped (0: the detector's own threshold alone)
    float region_min_margin = 0;          // and in a region cut for that marker (tracked or predicted by the map), this lower one
    bool record = true;                   // observations into the session's capture
    bool lockstep = false;                // the frame thread waits for each request it hands over (deterministic tests and replays)
    std::atomic<std::int64_t>* clock = nullptr;  // a test's clock instead of the monotonic one
};

// A marker the route expects to see: its black square's corners in the AR world (manual 40, "Marker map and localisation"), in AprilTag's order.
struct PredictedMarker {
    std::uint32_t id = 0;
    Vec3 corners[4]{};
};

// A marker the detector found, delivered to the game at the frame thread's next update after it was found.
struct Observation {
    Detection detection;          // corners in the pixels of the frame's intrinsics (a half-size image's are scaled up), the frame's timestamp
    std::uint64_t frame = 0;      // the session's index of the frame whose image it was found in
    bool region = false;          // found in a region around a tracked marker, else in a scan
    std::int64_t handed_ns = 0;   // the tracker's clock when its frame was handed to the detector
    std::int64_t found_ns = 0;    // when the detector returned it
    std::int64_t delivered_ns = 0;  // when the frame thread delivered it
};
// Whether a region cut for a tracked marker found it.
struct RegionResult {
    std::uint64_t frame = 0;
    std::uint32_t id = 0;
    bool hit = false;
};

struct TrackerStats {
    std::uint64_t frames = 0;        // new camera frames the tracker saw
    std::uint64_t requests = 0;      // handed to the detector
    std::uint64_t superseded = 0;    // replaced by a newer frame before the detector took them
    std::uint64_t scans = 0, regions = 0, region_hits = 0;  // processed by the detector
    std::uint64_t predicted = 0, predicted_hits = 0;        // regions cut for markers the map predicted, and those that found theirs
    std::uint64_t below_margin = 0;                         // markers dropped under min_margin or region_min_margin
    std::uint64_t observations = 0, tracked = 0;            // delivered; markers tracked now
    std::int64_t busy_ns = 0;        // the detector's time inside detect
    std::int64_t cpu_ns = 0;         // the detector thread's CPU time while it handled requests
    std::int64_t wall_ns = 0;        // since the start
    std::uint32_t scan_median_ns = 0, region_median_ns = 0;
    std::uint32_t frame_thread_median_ns = 0, frame_thread_p99_ns = 0;
    std::uint64_t frame_thread_max_ns = 0, frame_thread_ns = 0;  // the largest and the sum
    bool failed = false;             // the detector refused to open
};

class MarkerTracker {
public:
    MarkerTracker();
    ~MarkerTracker();
    MarkerTracker(const MarkerTracker&) = delete;
    MarkerTracker& operator=(const MarkerTracker&) = delete;

    // Starts the detector thread (none in replay of recorded detections); the session outlives the tracker.
    Status start(Session& session, const DetectorFunctions& detector, const TrackerOptions& options);
    void stop();
    [[nodiscard]] bool running() const noexcept;
    // The frame thread after each session update: delivers what the detector finished and hands a new image over; never waits (but in lockstep).
    void update();
    [[nodiscard]] std::span<const Observation> observations() const noexcept JAGE_LIFETIMEBOUND;  // delivered by the last update
    [[nodiscard]] std::span<const RegionResult> region_results() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] TrackerStats stats() const;
    // The markers the route expects in view; from the next update on, each in the image and not tracked gets a region, the tracked ones first.
    void predict(std::span<const PredictedMarker> markers);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Detection latency against a marker list (the proof of manual 40, "Marker detection"): an entry is a listed marker inside the image with
// its shortest edge at min_edge pixels or more after 15 frames below; its latency runs to the first observation of it delivered after.
class MarkerLatency {
public:
    explicit MarkerLatency(std::vector<MarkerPlacement> markers, float min_edge = 16);
    void frame(const Frame& frame, std::int64_t now_ns);           // each new camera frame, before the observations of the same update
    void observations(std::span<const Observation> delivered);    // each update's
    struct Marker {
        std::uint32_t id = 0;
        std::uint64_t entries = 0;
        std::vector<double> latency_ms;
        std::vector<std::uint64_t> latency_frames;
    };
    [[nodiscard]] std::span<const Marker> markers() const noexcept JAGE_LIFETIMEBOUND { return out_; }
    [[nodiscard]] static double quantile(std::vector<double> values, double q);

private:
    struct State {
        bool visible = false, waiting = false;
        std::uint32_t hidden = 15;
        std::uint64_t frame = 0;
        std::int64_t at_ns = 0;
    };
    std::vector<MarkerPlacement> list_;
    float min_edge_ = 16;
    std::vector<State> state_;
    std::vector<Marker> out_;
};

// The ECS side: an ArMarkerTracker entity starts the world's tracker on its session (manual 40, "Marker detection").
struct ArMarkerTracker {
    schema::StringId detector{};          // "oracle", "recorded" or the app's detector library
    schema::StringId markers{};           // the oracle's marker list (JSON)
    float budget = 0.35f;
    float max_scan_hz = 30;
    float tracked_scan_hz = 10;
    float region_scale = 3;
    std::uint32_t max_regions = 8;
    std::uint32_t legacy_period_ms = 0;
    float oracle_ns_per_pixel = 0;
    float min_margin = 0;                 // see TrackerOptions
    float region_min_margin = 0;
    bool record = true;
    bool lockstep = false;
    bool running = false;                 // written by the system
    std::uint64_t requests = 0;           // written by the system
    std::uint64_t observations = 0;       // written by the system
    std::uint32_t tracked = 0;            // written by the system
    float busy_share = 0;                 // written by the system
};
[[nodiscard]] MarkerTracker* marker_tracker_of(ecs::World& world JAGE_LIFETIMEBOUND);  // null while none runs

}  // namespace jage::ar

JAGE_SCHEMA_TRAITS_NAMED(jage::ar::ArMarkerTracker, "ArMarkerTracker");

JAGE_FP_STRICT_END
