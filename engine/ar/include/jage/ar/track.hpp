#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/ar/route.hpp"
#include "jage/spline/spline.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Route track and stations (manual 40, "Track and stations"): progress along a spline in the route frame and station triggers at arc lengths.
namespace jage::ar {

struct ProgressOptions {
    float reverse_m = 0.5f;     // progress goes back only once the projection is this far behind it
    float search_m = 10;        // the projection looks this far around the progress
    float max_offset_m = 20;    // a camera further from the track than this has no progress
    float resume_gap_s = 0.5f;  // a shown update this long after the shown one before (a suspended app) is a recovery like one after hiding
};
enum class StationPhase : std::uint8_t { Armed = 0, Inside = 1, Done = 2 };

// A station's window on the track and its rules.
struct StationSpec {
    std::uint64_t key = 0;      // the caller's: the entity id in the ECS
    float start = 0;            // metres along the track where it fires
    float length = 0;           // StationLeft at start plus this
    float late_m = 5;           // passed while hidden: fires on recovery when the progress is at most this far past start, else skipped
    float rearm_m = 20;         // fires again only after the progress went this far back before start (or the next lap); 0 or less: never
    bool restore = false;       // a key new to the progress takes phase and lap from here (a loaded game's saved state)
    StationPhase phase = StationPhase::Armed;
    std::uint32_t lap = 0;      // the lap its window is on
};
enum class StationEventKind : std::uint8_t { Entered = 0, Left = 1, Skipped = 2 };
struct StationEvent {
    std::uint64_t key = 0;
    StationEventKind kind = StationEventKind::Entered;
    bool late = false;              // the start passed while the route was hidden
    std::uint32_t lap = 0;
    double progress = 0;            // the progress at the event
    std::int64_t timestamp_ns = 0;  // the frame shown at the event
};

// A point of the AR world in the route frame of an alignment (the route's pose in the AR world).
[[nodiscard]] Vec3 route_point(const Pose& alignment, Vec3 world) noexcept;

class RouteProgress {
public:
    // The track, placed in the route frame by place, sampled every step metres for the projection.
    void configure(const spline::Curve& track, const ProgressOptions& options, const Pose& place = {}, double step = 0.25);
    void set_stations(std::span<const StationSpec> stations);  // keeps the state of keys it had
    void reset();                                             // progress unknown, every station armed
    void resume(double progress);                             // the progress of a loaded game, hidden until the next shown update
    // Once per step: shown is the route's visibility, camera the camera's place in the route frame.
    void update(bool shown, Vec3 camera, std::int64_t timestamp_ns);
    [[nodiscard]] double progress() const noexcept { return progress_; }   // unwrapped on a closed track
    [[nodiscard]] bool known() const noexcept { return known_; }
    [[nodiscard]] bool station(std::uint64_t key, StationPhase& phase, std::uint32_t& lap) const noexcept;  // false: no such key
    [[nodiscard]] double length() const noexcept { return length_; }
    [[nodiscard]] bool on_track() const noexcept { return on_track_; }
    [[nodiscard]] float offset() const noexcept { return static_cast<float>(offset_); }  // the camera's distance from the track
    [[nodiscard]] std::uint32_t lap() const noexcept;
    [[nodiscard]] std::span<const StationEvent> events() const noexcept JAGE_LIFETIMEBOUND { return events_; }  // of the last update
    // The track's point and the nearest arc length to a point: global or within window around near_distance.
    [[nodiscard]] double project(Vec3 p, double near_distance, double window, double& distance) const noexcept;
    [[nodiscard]] Vec3 point_at(double s) const noexcept;
    [[nodiscard]] std::int64_t update_ns() const noexcept { return update_ns_; }  // summed over updates
    [[nodiscard]] std::uint64_t updates() const noexcept { return updates_; }
    void add_system_ns(std::int64_t ns) noexcept { system_ns_ += ns; }
    [[nodiscard]] std::int64_t system_ns() const noexcept { return system_ns_; }  // the ECS system's whole track work, summed over steps

private:
    using Phase = StationPhase;
    struct Station {
        StationSpec spec;
        Phase phase = Phase::Armed;
        double start = 0;  // this lap's
        std::uint32_t lap = 0;
    };
    std::vector<Vec3> points_;   // the sampled track
    std::vector<double> s_;      // their arc lengths
    double length_ = 0;
    bool closed_ = false;
    ProgressOptions options_{};
    std::vector<Station> stations_;
    std::vector<StationEvent> events_, pending_;  // pending_: from set_stations, handed out by the next update
    double progress_ = 0, offset_ = 0, last_shown_ = -1e300;
    bool known_ = false, on_track_ = false, hidden_ = true, shown_before_ = false;
    std::int64_t shown_ns_ = 0, last_ns_ = 0;  // the frame times of the last shown update and of the last update
    std::int64_t update_ns_ = 0, system_ns_ = 0;
    std::uint64_t updates_ = 0;
    mutable std::vector<double> scratch_d_, scratch_s_;  // the projection's per-segment distances and arc lengths
};

// The ECS side: a RouteStation entity is a station of the world's ArRoute track; its trigger is set on its target's Animator when it is entered.
struct RouteStation {
    float start = 0;
    float length = 0;
    float late_m = 5;
    float rearm_m = 20;
    schema::EntityRef target{};             // an Animator entity
    schema::StringId trigger{};             // the parameter set on entering (the animator's trigger)
    bool inside = false;                    // written by the system
    std::uint32_t entered = 0;              // written by the system: Entered events so far
    std::uint32_t skipped = 0;              // written by the system
    bool late = false;                      // written by the system: the last Entered was late
    bool done = false;                      // written by the system: passed on its lap (fired, left or skipped)
    std::uint32_t lap = 0;                  // written by the system: the lap its window is on
};
[[nodiscard]] RouteProgress* route_progress_of(ecs::World& world JAGE_LIFETIMEBOUND);  // null while the world's route has no track
// The station events since the last take, oldest first, at most 1024 kept (the oldest go): the C# surface's queue.
std::size_t take_station_events(ecs::World& world, std::vector<StationEvent>& out);
void put_back_station_events(ecs::World& world, std::span<const StationEvent> events);  // ahead of the queue, for a taker that read only some

}  // namespace jage::ar

JAGE_SCHEMA_TRAITS_NAMED(jage::ar::RouteStation, "RouteStation");

JAGE_FP_STRICT_END
