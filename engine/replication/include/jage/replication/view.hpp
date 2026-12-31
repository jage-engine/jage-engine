#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/core/vec3d.hpp"

JAGE_FP_STRICT_BEGIN

// A rendered view of a replication session (manual 27, "Viewing a session"): it only reads the worlds the bench or `net session play` runs.
namespace jage::replication {

class LocalHost;

enum class ViewCamera : std::uint8_t { Orbit, Top, Follow };
[[nodiscard]] bool view_camera_from(std::string_view name, ViewCamera& out) noexcept;

struct ViewOptions {
    bool window = false;           // a window on the display, paced by it
    std::string capture;           // a folder for PNG frames (frame-000000.png on)
    std::string record;            // an MP4 through the platform's video encoder
    std::string csv;               // the overlay's values, one row per frame
    std::uint32_t width = 1920, height = 1080;
    std::uint32_t fps = 60;
    double from = 0;               // simulated seconds after the warm-up before the first captured frame
    double seconds = 0;            // seconds of captured frames; 0: to the end of the run
    ViewCamera camera = ViewCamera::Orbit;
    std::string camera_script;     // a JSON file of camera keys over time; empty: `camera`
    std::uint32_t focus = 0;       // the client whose interest, predictions and corrections are drawn
    bool overlay = true;
    std::string scene = "sea";     // "sea" or "ground"
    float area = 1000, radius = 200;
    core::Vec3d centre{};          // the area's centre in the world's coordinates: the picture's zero, whatever origin a world of the session has
    std::uint32_t clients = 0, npcs = 0;
};

// One server tick after its update, outside the timed part.
struct ViewTick {
    std::uint32_t repeat = 0;
    std::uint64_t tick = 0;        // the server's tick
    std::uint32_t hz = 30;
    bool measured = false;         // after the warm-up
    double server_ms = 0;          // this tick's server update
    std::int64_t second = -1;      // the last whole second closed (the bench's CSV row), -1 before the first
    double second_server_ms = 0, kbps_per_client = 0, corrections_per_client = 0, interest = 0;
    std::uint32_t connected = 0;
};

struct ViewReport {
    std::uint64_t ticks = 0, frames = 0, captured = 0, recorded = 0, missed = 0;
    double frame_ms_mean = 0, frame_ms_max = 0;  // the view's own CPU time per frame, read-back and encode included
    std::uint32_t warnings = 0;    // Warning and Error diagnostics emitted while it ran
    std::string error;
};

class SessionViewer {
public:
    virtual ~SessionViewer() = default;
    // false: stop the run (the window was closed, or a frame failed and finish() names why)
    [[nodiscard]] virtual bool tick(LocalHost& host, const ViewTick& t) = 0;
    [[nodiscard]] virtual ViewReport finish() = 0;
};

using ViewerFactory = std::unique_ptr<SessionViewer> (*)(const ViewOptions& options, std::string& error);
void set_viewer_factory(ViewerFactory factory) noexcept;
// Null with the reason when this build has no renderer or the view does not start.
[[nodiscard]] std::unique_ptr<SessionViewer> make_viewer(const ViewOptions& options, std::string& error);

// A tick's world: every server ghost's id and place (in doubles for a ghost with a WorldPosition), every client's simulated own bodies and its correction counters (FNV-1a 64).
class WorldHasher {
public:
    explicit WorldHasher(LocalHost& host);
    ~WorldHasher();
    WorldHasher(const WorldHasher&) = delete;
    WorldHasher& operator=(const WorldHasher&) = delete;
    [[nodiscard]] std::uint64_t hash();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The per-second values the bench writes, for a run that is not the bench (`net session play`).
class SecondMeter {
public:
    // after the server's update; true when the tick closed a second, `t` then holds it
    bool tick(LocalHost& host, std::uint32_t hz, ViewTick& t);

private:
    std::uint64_t ticks_ = 0, bytes0_ = 0, corrections0_ = 0;
    double ms_sum_ = 0, interest_sum_ = 0;
    std::int64_t second_ = -1;
    bool started_ = false;
};

// The run's hashes as `world-hashes.csv` rows (repeat, tick, hash) under `folder`.
bool write_world_hashes(const std::string& folder, const std::vector<std::vector<std::uint64_t>>& repeats, std::string& error);

}  // namespace jage::replication

JAGE_FP_STRICT_END
