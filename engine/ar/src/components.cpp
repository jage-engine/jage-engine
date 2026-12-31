// The AR components, a world's session and the systems that drive it, place the AR camera and move anchored entities (manual 40).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "jage/ar/ar.hpp"
#include "jage/ar/markers.hpp"
#include "jage/ar/route.hpp"
#include "jage/ar/track.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/spline.hpp"

using ArBackend = jage::ar::BackendKind;
using ArSessionState = jage::ar::SessionState;
using ArTrackingState = jage::ar::TrackingState;
using ArTrackingFailure = jage::ar::TrackingFailure;
using ArFacing = jage::ar::Facing;
using ArFocusMode = jage::ar::FocusMode;
using ArCameraMatch = jage::ar::CameraMatch;
using ArLightMode = jage::ar::LightMode;
using ArThermalStatus = jage::ar::ThermalStatus;
using ArCaptureImages = jage::ar::CaptureImages;
using ArSession = jage::ar::ArSession;
using ArCamera = jage::ar::ArCamera;
using ArAnchor = jage::ar::ArAnchor;
using ArMarkerTracker = jage::ar::ArMarkerTracker;
using ArRoute = jage::ar::ArRoute;
using ArRouteState = jage::ar::RouteState;
using RouteStation = jage::ar::RouteStation;

JAGE_ENUM(ArBackend, {"Auto", 0}, {"Null", 1}, {"ArCore", 2}, {"ArKit", 3});
JAGE_ENUM(ArSessionState, {"Closed", 0}, {"Paused", 1}, {"Running", 2}, {"Finished", 3}, {"Failed", 4});
JAGE_ENUM(ArTrackingState, {"Tracking", 0}, {"Paused", 1}, {"Stopped", 2});
JAGE_ENUM(ArTrackingFailure, {"None", 0}, {"BadState", 1}, {"InsufficientLight", 2}, {"ExcessiveMotion", 3}, {"InsufficientFeatures", 4}, {"CameraUnavailable", 5});
JAGE_ENUM(ArFacing, {"Back", 0}, {"Front", 1});
JAGE_ENUM(ArFocusMode, {"Auto", 0}, {"Fixed", 1});
JAGE_ENUM(ArCameraMatch, {"Texture", 0}, {"Image", 1});
JAGE_ENUM(ArLightMode, {"Disabled", 0}, {"AmbientIntensity", 1});
JAGE_ENUM(ArThermalStatus, {"None", 0}, {"Light", 1}, {"Moderate", 2}, {"Severe", 3}, {"Critical", 4}, {"Emergency", 5}, {"Shutdown", 6}, {"Unknown", 7});
JAGE_ENUM(ArCaptureImages, {"None", 0}, {"Full", 1}, {"Half", 2});
JAGE_ENUM(ArRouteState, {"Searching", 0}, {"Localised", 1});

JAGE_COMPONENT_IMPL(ArSession, 1) {
    b.doc("the world's AR session (one per world, the lowest entity id wins): backend, recording, camera request and the state the system reports");
    JAGE_FIELD(backend).doc("Auto: the platform's device backend when the build has one, else the null backend replaying the recording");
    JAGE_FIELD(recording).doc("the null backend's recording file (JAGE's AR recording format)");
    JAGE_FIELD(loop).doc("the null backend starts the recording over at its end");
    JAGE_FIELD(paused).doc("pauses the session (camera off, anchors keep their poses); clearing it resumes");
    JAGE_FIELD(camera_width).doc("the camera image size asked for in pixels; the backend picks the closest config");
    JAGE_FIELD(camera_height).doc("the camera image height asked for in pixels");
    JAGE_FIELD(target_fps).doc("30 or 60 frames per second asked for");
    JAGE_FIELD(facing).doc("the back or the front camera");
    JAGE_FIELD(camera_match).doc("Texture: camera_width x camera_height is compared with each config's GPU texture; Image: with its CPU image, the one a detector reads");
    JAGE_FIELD(focus).doc("Auto: the camera focuses continuously; Fixed: the lens stays at ARCore's fixed focus (manual 40, Camera configs and focus)");
    JAGE_FIELD(max_exposure_ms).min(0).doc("maximum camera exposure in milliseconds (0: uncapped auto-exposure); applied live where supported (manual 40, Exposure cap)");
    JAGE_FIELD(plane_detection).doc("detects horizontal planes for the hit test");
    JAGE_FIELD(light).doc("AmbientIntensity: a light estimate per frame");
    JAGE_FIELD(cpu_image).doc("the luminance plane of every frame for detectors in game code");
    JAGE_FIELD(state).read_only().doc("Closed, Paused, Running, Finished (a recording without loop ran out) or Failed; written by the system");
    JAGE_FIELD(tracking).read_only().doc("the camera's tracking state; written by the system");
    JAGE_FIELD(failure).read_only().doc("why tracking paused; written by the system");
    JAGE_FIELD(frame).read_only().doc("the number of camera frames seen; written by the system");
    JAGE_FIELD(timestamp_ns).read_only().doc("the capture time of the frame on the backend's clock; written by the system");
    JAGE_FIELD(image_width).read_only().doc("the chosen camera config's image width; written by the system");
    JAGE_FIELD(image_height).read_only().doc("the chosen camera config's image height; written by the system");
    JAGE_FIELD(min_fps).read_only().doc("the chosen config's lowest frame rate; written by the system");
    JAGE_FIELD(max_fps).read_only().doc("the chosen config's highest frame rate; written by the system");
    JAGE_FIELD(thermal).read_only().doc("the platform's thermal status; written by the system");
    JAGE_FIELD(thermal_headroom).read_only().doc("the platform's thermal headroom, 1 at severe throttling, NaN unknown; written by the system");
}
JAGE_COMPONENT_IMPL(ArCamera, 1) {
    b.doc("the entity the renderer sees the AR world through: the system writes its Transform from the camera pose of each frame (give it no parent)");
    JAGE_FIELD(near_plane).min(0.001).doc("metres to the near clip plane of the AR projection");
    JAGE_FIELD(far_plane).min(0.01).doc("metres to the far clip plane");
    JAGE_FIELD(background).doc("draws the frame's camera image behind the scene, in place of the sky (manual 40, Camera background)");
    JAGE_FIELD(light_estimate).doc("the frame's light estimate scales the scene's main light and ambient (manual 40, Light estimate)");
    JAGE_FIELD(lens).read_only().doc("the frame's projection: scale x, scale y, offset x, offset y (manual 40, Projection); written by the system");
    JAGE_FIELD(tracking).read_only().doc("the camera's tracking state; written by the system");
    JAGE_FIELD(frame).read_only().doc("the frame whose pose and lens the camera has, the image the background shows; written by the system");
}
JAGE_COMPONENT_IMPL(ArMarkerTracker, 1) {
    b.doc("starts the world's marker tracker on its session: a detector thread, regions around tracked markers, scans paced by a budget (manual 40, Marker detection)");
    JAGE_FIELD(detector).doc("oracle (the stand-in over a marker list), recorded (the replay's recorded detections) or the app's detector library by name");
    JAGE_FIELD(markers).doc("the oracle's marker list (JSON, jage ar ride --markers-out)");
    JAGE_FIELD(budget).min(0.01).max(1).doc("the detector thread's busy share of one core that whole-image scans may use");
    JAGE_FIELD(max_scan_hz).min(0).doc("whole-image scans per second at most while no marker is tracked");
    JAGE_FIELD(tracked_scan_hz).min(0).doc("whole-image scans per second at most while a marker is tracked");
    JAGE_FIELD(region_scale).min(1).doc("a region's side as a multiple of the tracked marker's extent in the image");
    JAGE_FIELD(max_regions).max(64).doc("regions handed over per frame at most");
    JAGE_FIELD(legacy_period_ms).doc("above 0: one whole-image scan at most every this many ms and one in flight, no regions (the earlier app's schedule)");
    JAGE_FIELD(oracle_ns_per_pixel).min(0).doc("the oracle's modelled cost per region pixel, spun on the detector thread (14 is 29 ms per 1920 x 1080)");
    JAGE_FIELD(min_margin).min(0).doc("a scan's marker below this decision margin is dropped; 0: the detector's own threshold alone");
    JAGE_FIELD(region_min_margin).min(0).doc("the lower margin enough in a region cut for that very marker, tracked or predicted by the route's map");
    JAGE_FIELD(record).doc("writes every observation into the session's capture");
    JAGE_FIELD(lockstep).doc("the frame thread waits for each request it hands over: deterministic replays and tests");
    JAGE_FIELD(running).read_only().doc("the tracker runs; written by the system");
    JAGE_FIELD(requests).read_only().doc("frames handed to the detector; written by the system");
    JAGE_FIELD(observations).read_only().doc("markers delivered; written by the system");
    JAGE_FIELD(tracked).read_only().doc("markers tracked now; written by the system");
    JAGE_FIELD(busy_share).read_only().doc("the detector's busy time over the wall time since the start; written by the system");
}
JAGE_COMPONENT_IMPL(ArRoute, 1) {
    b.doc("places content authored in the route frame: the system writes the entity's Transform from the marker map's alignment and hides its children while not localised or not tracking (manual 40, Marker map and localisation)");
    JAGE_FIELD(map).doc("the marker map (JSON: id, size, pose in the route frame, sigma_position, sigma_yaw per marker)");
    JAGE_FIELD(hide_while_not_tracking).doc("hides the children while the camera does not track; off, they stay at the alignment held by the anchors");
    JAGE_FIELD(ambiguity_ratio).min(1).doc("a first localisation commits when the second yaw branch's corner error is this many times the best's");
    JAGE_FIELD(commit_yaw_deg).min(0.01).doc("and its yaw is known to this many degrees (the spread from the solve's normal matrix)");
    JAGE_FIELD(prior_yaw_deg).min(0).doc("once localised, the held yaw is a prior of this spread in each frame's solve (0: none)");
    JAGE_FIELD(accept_px).min(0.1).doc("a measurement whose corner RMS in pixels at 1080 lines is above this is rejected");
    JAGE_FIELD(window).min(1).doc("while searching, the sightings of this many latest frames (at most 1 s) are solved together");
    JAGE_FIELD(search_after).min(1).doc("once localised, this many rejected measurements in a row send the route back to searching (hidden)");
    JAGE_FIELD(use_anchors).doc("one session anchor per measured marker carries the alignment between measurements; off, it holds as measured");
    JAGE_FIELD(filter).doc("a one-euro filter steadies the alignment at each measurement and two disagreeing measurements in a row snap it (manual 40, Steadiness)");
    JAGE_FIELD(min_cutoff_hz).min(0.01).doc("the filter's cutoff at rest for the shift; lower is steadier and lags more");
    JAGE_FIELD(beta).min(0).doc("the shift's cutoff grows by this per metre per second of the alignment's change");
    JAGE_FIELD(yaw_min_cutoff_hz).min(0.01).doc("the filter's cutoff at rest for the yaw");
    JAGE_FIELD(yaw_beta).min(0).doc("the yaw's cutoff grows by this per radian per second");
    JAGE_FIELD(snap_px).min(0.5).doc("a measurement the held alignment misses by more than this many pixels at 1080 lines and 3 times its usual miss disagrees");
    JAGE_FIELD(track).doc("an entity with a Spline whose points are in the route frame (a child of the route entity, its own position and rotation applied): the progress follows the camera along it (manual 40, Track and stations)");
    JAGE_FIELD(reverse_m).min(0).doc("the progress goes back only once the camera's place on the track is this many metres behind it, then to that place plus this");
    JAGE_FIELD(state).read_only().doc("Searching or Localised; written by the system");
    JAGE_FIELD(visible).read_only().doc("the children are shown; written by the system");
    JAGE_FIELD(measurements).read_only().doc("accepted measurements of the alignment; written by the system");
    JAGE_FIELD(anchors).read_only().doc("session anchors held, one per measured marker; written by the system");
    JAGE_FIELD(snaps).read_only().doc("times the alignment snapped to two disagreeing measurements; written by the system");
    JAGE_FIELD(residual_px).read_only().doc("the last accepted measurement's corner RMS in pixels at 1080 lines; written by the system");
    JAGE_FIELD(progress).read_only().doc("metres along the track from the filtered alignment, unwrapped over a closed track's laps; written by the system");
    JAGE_FIELD(on_track).read_only().doc("the progress followed the camera at this step (shown, tracking, within 20 m of the track); written by the system");
    JAGE_FIELD(lap).read_only().doc("a closed track's lap; written by the system");
    JAGE_FIELD(progress_known).read_only().doc("the progress followed the camera once: a loaded game resumes from progress and the stations' saved state; written by the system");
    JAGE_FIELD(progress_stamp).read_only().doc("the system's step count at its last write: a restored world's older stamp makes it resume from the saved state; written by the system");
}
JAGE_COMPONENT_IMPL(RouteStation, 1) {
    b.doc("a station on the ArRoute's track: entered at start metres, left at start plus length, once per pass (manual 40, Track and stations)");
    JAGE_FIELD(start).min(0).doc("metres along the track where the station fires");
    JAGE_FIELD(length).min(0).doc("metres after start where it is left");
    JAGE_FIELD(late_m).min(0).doc("a start passed while the route was hidden fires once on recovery when the progress is at most this far past it, else it is skipped");
    JAGE_FIELD(rearm_m).doc("the station fires again only after the progress went this many metres back before start (or on a closed track's next lap); 0 or less: never");
    JAGE_FIELD(target).doc("an Animator entity whose trigger is set when the station is entered");
    JAGE_FIELD(trigger).doc("the animator parameter set to 1 on entering (a trigger or a bool)");
    JAGE_FIELD(inside).read_only().doc("between entered and left; written by the system");
    JAGE_FIELD(entered).read_only().doc("times entered; written by the system");
    JAGE_FIELD(skipped).read_only().doc("times passed while hidden beyond late_m; written by the system");
    JAGE_FIELD(late).read_only().doc("the last entry came on recovery after its start passed while hidden; written by the system");
    JAGE_FIELD(done).read_only().doc("passed on its lap (entered and left, or skipped): a loaded game does not fire it again; written by the system");
    JAGE_FIELD(lap).read_only().doc("the lap its window is on (a closed track); written by the system");
}
JAGE_COMPONENT_IMPL(ArAnchor, 1) {
    b.doc("an entity that follows a session anchor: the system writes its Transform from the anchor's pose while it tracks (give it no parent)");
    JAGE_FIELD(anchor).read_only().doc("the session's anchor id; set when the entity is anchored");
    JAGE_FIELD(trackable).read_only().doc("the plane the anchor rides on; 0 a free anchor");
    JAGE_FIELD(tracking).read_only().doc("the anchor's tracking state; written by the system");
}

namespace jage::ar {

void link_ar_components() noexcept { scene::link_builtin_components(); }

namespace {

struct WorldSession {
    Session session;
    std::uint64_t key = 0;     // the ArSession fields the open session was made from
    bool refused = false;      // the open with this key failed; wait for another key
    bool pending = false;      // the device was not ready (Status::Pending): open again
    std::int64_t clock_ns = 0;
    OracleOptions oracle;                     // the oracle detector's list, kept while the tracker uses it
    std::uint64_t marker_key = 0;             // the ArMarkerTracker fields the running tracker was made from
    std::unique_ptr<MarkerTracker> tracker;   // stopped before the session closes
    std::atomic<std::int64_t> marker_clock{0};  // a lockstep tracker's clock: the session's, plus the oracle's modelled cost
    std::uint64_t route_key = 0;              // the ArRoute fields the localiser was made from
    std::unique_ptr<RouteLocaliser> route;
    std::vector<ecs::Entity> hidden;          // the route's children the system disabled
    ecs::Entity hidden_owner{};               // the route they belong to
    std::unique_ptr<RouteProgress> progress;  // while the route has a track
    std::uint64_t progress_stamp = 0;         // written into ArRoute::progress_stamp each step
    std::uint64_t track_key = 0, stations_key = 0;
    std::vector<StationEvent> queue;          // for take_station_events
};

struct Sessions {
    std::mutex mutex;
    std::map<const ecs::World*, std::unique_ptr<WorldSession>> map;
};
Sessions& sessions() {
    static Sessions* s = new Sessions;
    return *s;
}

WorldSession* find(const ecs::World& world, bool create) {
    Sessions& all = sessions();
    const std::lock_guard<std::mutex> lock(all.mutex);
    const auto it = all.map.find(&world);
    if (it != all.map.end()) return it->second.get();
    if (!create) return nullptr;
    return all.map.emplace(&world, std::make_unique<WorldSession>()).first->second.get();
}

std::uint64_t open_key(const ArSession& s) {
    std::uint64_t h = 0;
    auto mix = [&h](const auto& v) { h = core::xxh64(&v, sizeof v, h); };
    mix(static_cast<std::uint8_t>(s.backend));
    mix(s.recording.hash);
    mix(static_cast<std::uint8_t>(s.loop));
    mix(static_cast<std::uint8_t>(s.plane_detection));
    mix(static_cast<std::uint8_t>(s.light));
    mix(static_cast<std::uint8_t>(s.cpu_image));
    return h | 1;
}

std::vector<ecs::Entity> enabled_with(ecs::World& w, std::initializer_list<ecs::TypeId> types) {
    std::vector<ecs::Entity> out;
    ecs::Query q(w, ecs::QueryDesc{std::vector<ecs::TypeId>(types), {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r)) out.push_back(v.entities()[r]);
    std::sort(out.begin(), out.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
    return out;
}

void drive_session(ecs::World& w, const sim::Tick& tick, void*) {
    JAGE_PROFILE_ZONE("ar.session", "ar");
    const std::vector<ecs::Entity> owners = enabled_with(w, {ecs::type_id<ArSession>()});
    if (owners.empty()) {
        // the next ArSession opens again, also after an open that failed
        if (WorldSession* ws = find(w, false); ws != nullptr && (ws->key != 0 || ws->session.state() != SessionState::Closed))
            ws->tracker.reset(), ws->marker_key = 0, ws->route.reset(), ws->route_key = 0, ws->progress.reset(), ws->track_key = 0, ws->key = 0, ws->refused = ws->pending = false, ws->session.close();
        return;
    }
    ArSession& s = *w.get<ArSession>(owners.front());
    WorldSession& ws = *find(w, true);
    const std::uint64_t key = open_key(s);
    if (key != ws.key || ws.pending) {
        if (key != ws.key) {
            ws.tracker.reset();
            ws.marker_key = 0;
            ws.route.reset();
            ws.route_key = 0;
            ws.progress.reset();
            ws.track_key = 0;
            ws.session.close();
            ws.key = key;
            ws.clock_ns = 0;
        }
        ws.refused = false;
        SessionConfig config;
        config.backend = s.backend;
        config.recording = std::string(schema::intern_text(s.recording));
        config.loop = s.loop;
        config.camera = {s.camera_width, s.camera_height, s.target_fps, s.facing, s.camera_match};
        config.focus = s.focus;
        config.max_exposure_ns = 0;  // Applied below via set_max_exposure_ns so unsupported caps warn and reset.
        config.plane_detection = s.plane_detection;
        config.light = s.light;
        config.cpu_image = s.cpu_image;
        const Status opened = ws.session.open(config);
        ws.pending = opened == Status::Pending;  // tried again at the next step, the session stays closed meanwhile
        ws.refused = opened != Status::Ok && !ws.pending;
    }
    Session& session = ws.session;
    if (!ws.refused && !ws.pending) {
        const CameraRequest request{s.camera_width, s.camera_height, s.target_fps, s.facing, s.camera_match};
        if (!(request == session.config().camera)) {
            const bool running = session.state() == SessionState::Running;
            if (running) (void)session.pause();
            if (session.set_camera(request) != Status::Ok) core::emit(core::Severity::Warning, "ar", "the camera request has no config; the session keeps its camera");
            if (running) (void)session.resume();
        }
        if (s.focus != session.config().focus && session.set_focus(s.focus) != Status::Ok) {
            core::emit(core::Severity::Warning, "ar", "the camera refused the focus mode; the session keeps its focus");
            s.focus = session.config().focus;
        }
        const std::int64_t want_exposure = (std::isfinite(s.max_exposure_ms) && s.max_exposure_ms > 0.0f)
                                               ? core::saturate_cast<std::int64_t>(std::round(static_cast<double>(s.max_exposure_ms) * 1e6))
                                               : 0;
        if (want_exposure != session.config().max_exposure_ns && session.set_max_exposure_ns(want_exposure) != Status::Ok) {
            core::emit(core::Severity::Warning, "ar", "the camera refused the exposure cap; the session keeps its exposure cap");
            s.max_exposure_ms = static_cast<float>(static_cast<double>(session.config().max_exposure_ns) / 1e6);
        }
        if (s.paused) (void)session.pause();
        else if (session.state() == SessionState::Paused) (void)session.resume();
        if (session.state() == SessionState::Running) {
            ws.clock_ns += tick.dt_ns;
            (void)session.update(ws.clock_ns);
        }
    }
    const Frame& f = session.frame();
    const CameraConfig c = session.camera_config();
    s.state = ws.refused ? SessionState::Failed : session.state();
    s.tracking = f.tracking;
    s.failure = f.failure;
    s.frame = f.index;
    s.timestamp_ns = f.timestamp_ns;
    s.image_width = c.image_width;
    s.image_height = c.image_height;
    s.min_fps = c.min_fps;
    s.max_fps = c.max_fps;
    s.thermal = f.thermal.status;
    s.thermal_headroom = f.thermal.headroom;
}

void place_cameras(ecs::World& w, const sim::Tick&, void*) {
    JAGE_PROFILE_ZONE("ar.camera", "ar");
    const Session* session = session_of(w);
    if (session == nullptr || session->frame().index == 0) return;
    const Frame& f = session->frame();
    for (const ecs::Entity e : enabled_with(w, {ecs::type_id<ArCamera>(), ecs::type_id<scene::Transform>()})) {
        ArCamera& c = *w.get<ArCamera>(e);
        c.lens = {f.lens.scale_x, f.lens.scale_y, f.lens.offset_x, f.lens.offset_y};
        c.tracking = f.tracking;
        c.frame = f.index;
        if (f.tracking != TrackingState::Tracking) continue;
        scene::Transform& t = *w.get<scene::Transform>(e);
        t.position = f.camera.position;
        t.rotation = f.camera.rotation;
    }
}

void follow_anchors(ecs::World& w, const sim::Tick&, void*) {
    JAGE_PROFILE_ZONE("ar.anchors", "ar");
    const Session* session = session_of(w);
    for (const ecs::Entity e : enabled_with(w, {ecs::type_id<ArAnchor>(), ecs::type_id<scene::Transform>()})) {
        ArAnchor& a = *w.get<ArAnchor>(e);
        AnchorInfo info;
        if (session == nullptr || session->anchor(a.anchor, info) != Status::Ok) {
            a.tracking = TrackingState::Stopped;
            continue;
        }
        a.tracking = info.tracking;
        if (info.tracking != TrackingState::Tracking) continue;
        scene::Transform& t = *w.get<scene::Transform>(e);
        t.position = info.pose.position;
        t.rotation = info.pose.rotation;
    }
}

std::uint64_t marker_key(const ArMarkerTracker& t) {
    std::uint64_t h = 0;
    auto mix = [&h](const auto& v) { h = core::xxh64(&v, sizeof v, h); };
    mix(t.detector.hash), mix(t.markers.hash), mix(t.budget), mix(t.max_scan_hz), mix(t.tracked_scan_hz), mix(t.region_scale), mix(t.max_regions);
    mix(t.legacy_period_ms), mix(t.oracle_ns_per_pixel), mix(static_cast<std::uint8_t>(t.record)), mix(static_cast<std::uint8_t>(t.lockstep));
    mix(t.min_margin), mix(t.region_min_margin);
    return h | 1;
}

// One cached query per simulation: without an ArMarkerTracker entity a step costs its two counter compares and an empty loop.
struct MarkersState {
    std::unique_ptr<ecs::Query> query;
    bool active = false;
};

Status start_tracker(WorldSession& ws, const ArMarkerTracker& c) {
    const std::string name(schema::intern_text(c.detector));
    DetectorFunctions functions;
    std::string error;
    if (name == "oracle") {
        std::string text;
        const std::string list(schema::intern_text(c.markers));
        ws.oracle = {};
        if (!platform::read_text(list, text) || parse_marker_list(text, ws.oracle.markers, error) != Status::Ok) {
            core::emit(core::Severity::Error, "ar", "the oracle's marker list " + list + " does not read: " + error);
            return Status::Io;
        }
        ws.oracle.ns_per_pixel = static_cast<double>(c.oracle_ns_per_pixel);
        functions = oracle_detector(ws.oracle);
    } else if (name != "recorded") {
        if (load_detector(name, functions, error) != Status::Ok) {
            core::emit(core::Severity::Error, "ar", "the marker detector does not load: " + error);
            return Status::NotFound;
        }
    }
    TrackerOptions o;
    o.budget = c.budget, o.max_scan_hz = c.max_scan_hz, o.tracked_scan_hz = c.tracked_scan_hz, o.region_scale = c.region_scale, o.max_regions = c.max_regions;
    o.legacy_period_ms = c.legacy_period_ms, o.record = c.record, o.lockstep = c.lockstep;
    o.min_margin = std::max(0.0f, c.min_margin), o.region_min_margin = std::max(0.0f, c.region_min_margin);
    // lockstep runs on the simulation's clock, so the schedule and the counts are the same on every run and machine
    if (c.lockstep) {
        ws.marker_clock.store(ws.clock_ns);
        o.clock = &ws.marker_clock;
        if (name == "oracle") ws.oracle.clock = &ws.marker_clock;
    }
    auto tracker = std::make_unique<MarkerTracker>();
    const Status s = tracker->start(ws.session, functions, o);
    if (s != Status::Ok) {
        core::emit(core::Severity::Error, "ar", "the marker tracker does not start: " + std::string(status_name(s)));
        return s;
    }
    ws.tracker = std::move(tracker);
    return Status::Ok;
}

void drive_markers(ecs::World& w, const sim::Tick&, void* user) {
    MarkersState& st = *static_cast<MarkersState*>(user);
    ecs::Entity owner{};
    bool any = false;
    for (ecs::ChunkView& v : st.query->chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r) && (!any || v.entities()[r].id() < owner.id())) owner = v.entities()[r], any = true;
    if (!any) {
        if (st.active) {
            if (WorldSession* ws = find(w, false); ws != nullptr) ws->tracker.reset(), ws->marker_key = 0;
            st.active = false;
        }
        return;
    }
    JAGE_PROFILE_ZONE("ar.markers", "ar");
    st.active = true;
    ArMarkerTracker& c = *w.get<ArMarkerTracker>(owner);
    WorldSession* ws = find(w, false);
    if (ws == nullptr || ws->session.state() == SessionState::Closed) {
        c.running = false;
        return;
    }
    const std::uint64_t key = marker_key(c);
    if (key != ws->marker_key) {
        ws->tracker.reset();
        ws->marker_key = key;
        (void)start_tracker(*ws, c);
    }
    if (ws->tracker == nullptr) {
        c.running = false;
        return;
    }
    if (c.lockstep) ws->marker_clock.store(std::max(ws->marker_clock.load(), ws->clock_ns));
    ws->tracker->update();
    const TrackerStats s = ws->tracker->stats();
    c.running = !s.failed;
    c.requests = s.requests;
    c.observations = s.observations;
    c.tracked = static_cast<std::uint32_t>(s.tracked);
    c.busy_share = s.wall_ns > 0 ? static_cast<float>(static_cast<double>(s.busy_ns) / static_cast<double>(s.wall_ns)) : 0;
}

std::uint64_t route_key(const ArRoute& r) {
    std::uint64_t h = 0;
    auto mix = [&h](const auto& v) { h = core::xxh64(&v, sizeof v, h); };
    mix(r.map.hash), mix(static_cast<std::uint8_t>(r.hide_while_not_tracking)), mix(r.ambiguity_ratio), mix(r.commit_yaw_deg), mix(r.prior_yaw_deg), mix(r.accept_px), mix(r.window), mix(r.search_after),
        mix(static_cast<std::uint8_t>(r.use_anchors)), mix(static_cast<std::uint8_t>(r.filter)), mix(r.min_cutoff_hz), mix(r.beta), mix(r.yaw_min_cutoff_hz), mix(r.yaw_beta),
        mix(r.snap_px);
    return h | 1;
}

constexpr float kPredictRange = 30;  // metres: map markers further from the camera get no predicted region

struct RouteSystemState {
    std::unique_ptr<ecs::Query> query, stations;
    std::vector<PredictedMarker> expected;
    std::vector<ecs::Entity> found;  // the enabled stations of a step, by id
    bool active = false;
};

// Children of the route are disabled while hidden (a walk per step only while hidden) and exactly those are enabled again.
void show_route(ecs::World& w, ecs::Entity owner, bool visible, std::vector<ecs::Entity>& hidden) {
    if (visible) {
        for (const ecs::Entity e : hidden)
            if (w.alive(e)) w.set_enabled(e, true);
        hidden.clear();
        return;
    }
    std::vector<ecs::Entity> stack;
    if (w.alive(owner))
        for (const schema::EntityRef& c : ecs::children_of(w, owner)) stack.push_back(ecs::Entity::from_id(c.id));
    while (!stack.empty()) {
        const ecs::Entity e = stack.back();
        stack.pop_back();
        if (!w.alive(e)) continue;
        if (w.enabled(e)) w.set_enabled(e, false), hidden.push_back(e);
        for (const schema::EntityRef& c : ecs::children_of(w, e)) stack.push_back(ecs::Entity::from_id(c.id));
    }
}

// Content far from every marker carries the yaw's error times its distance: each direct child more than 8 m from all of them is named once.
void warn_far_content(const ecs::World& w, ecs::Entity owner, const MarkerMap& map, const std::string& path) {
    if (map.markers.empty()) return;
    for (const schema::EntityRef& c : ecs::children_of(w, owner)) {
        const ecs::Entity e = ecs::Entity::from_id(c.id);
        const scene::Transform* t = w.alive(e) ? w.get_read<scene::Transform>(e) : nullptr;
        if (t == nullptr) continue;
        double nearest = -1;
        for (const MapMarker& m : map.markers) {
            const double dx = static_cast<double>(t->position.x) - static_cast<double>(m.pose.position.x), dy = static_cast<double>(t->position.y) - static_cast<double>(m.pose.position.y),
                         dz = static_cast<double>(t->position.z) - static_cast<double>(m.pose.position.z);
            const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
            nearest = nearest < 0 ? d : std::min(nearest, d);
        }
        if (nearest > 8)
            core::emit(core::Severity::Warning, "ar", "route " + path + ": entity " + std::to_string(c.id) + " is " + std::to_string(nearest) + " m from the nearest marker; its error grows with that distance (manual 40)");
    }
}


// An animator parameter set to 1 through the script ABI, when the animation module is linked.
void set_trigger(ecs::World& w, schema::EntityRef target, schema::StringId trigger) {
    const std::string_view name = schema::intern_text(trigger);
    if (target.id == 0 || name.empty() || !w.alive(ecs::Entity::from_id(target.id))) return;
    const JageApi& api = scripting::api();
    if (api.anim_parameter == nullptr || api.anim_set == nullptr) return;
    const std::int32_t index = api.anim_parameter(scripting::handle(w), target.id, name.data(), static_cast<std::uint32_t>(name.size()), 0);
    if (index < 0 || api.anim_set(scripting::handle(w), target.id, index, 1.0f) == 0)
        core::emit(core::Severity::Warning, "ar", "station trigger " + std::string(name) + " is not a parameter of entity " + std::to_string(target.id) + "'s animator");
}

// The track's progress from the filtered alignment and the stations' events (manual 40, "Track and stations").
void drive_track(ecs::World& w, ecs::Entity owner, ArRoute& c, WorldSession& ws, const RouteLocaliser& route, RouteSystemState& st) {
    const std::int64_t t0 = platform::monotonic_ns();
    const ecs::Entity track = ecs::Entity::from_id(c.track.id);
    const spline::Spline* sp = c.track.id != 0 && w.alive(track) ? w.get_read<spline::Spline>(track) : nullptr;
    if (sp == nullptr) {
        if (ws.progress != nullptr) ws.progress.reset(), ws.track_key = 0;
        c.progress = 0, c.on_track = false, c.lap = 0, c.progress_known = false;
        return;
    }
    Pose place;
    if (track != owner)
        if (const scene::Transform* t = w.get_read<scene::Transform>(track); t != nullptr) place = {t->position, t->rotation};
    std::uint64_t key = core::xxh64(sp->points.data(), sp->points.size() * sizeof(Vec3), c.track.id);
    auto mix = [&key](const auto& v) { key = core::xxh64(&v, sizeof v, key); };
    mix(static_cast<std::uint8_t>(sp->closed)), mix(sp->tension), mix(sp->samples_per_segment), mix(c.reverse_m), mix(place.position), mix(place.rotation);
    key |= 1;
    // a loaded game (no progress yet) or a restored world (an older stamp) resumes from the components' saved state; a new track starts over
    const bool restored = ws.progress != nullptr && c.progress_stamp != ws.progress_stamp;
    bool restoring = false;
    if (ws.progress == nullptr || key != ws.track_key || restored) {
        restoring = (ws.progress == nullptr || restored) && c.progress_known;
        ws.progress = std::make_unique<RouteProgress>();
        ProgressOptions o;
        o.reverse_m = std::max(0.0f, c.reverse_m);
        ws.progress->configure(spline::Curve::from(*sp), o, place);
        ws.track_key = key, ws.stations_key = 0;
        if (restoring) ws.progress->resume(static_cast<double>(c.progress));
        else
            for (ecs::ChunkView& v : st.stations->chunks())
                for (std::uint32_t r = 0; r < v.count; ++r)
                    if (RouteStation* rs = w.get<RouteStation>(v.entities()[r]); rs != nullptr) rs->inside = false, rs->late = false, rs->done = false, rs->lap = 0;
    }
    RouteProgress& progress = *ws.progress;
    std::vector<ecs::Entity>& stations = st.found;
    stations.clear();
    // a station the route hid with its children stays a station
    for (ecs::ChunkView& v : st.stations->chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r) || std::find(ws.hidden.begin(), ws.hidden.end(), v.entities()[r]) != ws.hidden.end()) stations.push_back(v.entities()[r]);
    std::sort(stations.begin(), stations.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
    std::uint64_t skey = 1;
    for (const ecs::Entity e : stations) {
        const RouteStation& r = *w.get_read<RouteStation>(e);
        const float v[4] = {r.start, r.length, r.late_m, r.rearm_m};
        const std::uint64_t id = e.id();
        skey = core::xxh64(v, sizeof v, core::xxh64(&id, sizeof id, skey));
    }
    if (skey != ws.stations_key) {
        std::vector<StationSpec> specs;
        for (const ecs::Entity e : stations) {
            const RouteStation& r = *w.get_read<RouteStation>(e);
            StationSpec spec{e.id(), std::max(0.0f, r.start), std::max(0.0f, r.length), std::max(0.0f, r.late_m), r.rearm_m};
            spec.restore = restoring;
            spec.phase = r.inside ? StationPhase::Inside : r.done ? StationPhase::Done : StationPhase::Armed;
            spec.lap = r.lap;
            specs.push_back(spec);
        }
        progress.set_stations(specs);
        ws.stations_key = skey;
    }
    const Frame& f = ws.session.frame();
    const bool shown = route.state() == RouteState::Localised && route.visible() && f.tracking == TrackingState::Tracking;
    progress.update(shown, shown ? route_point(route.pose(), f.camera.position) : Vec3{}, f.timestamp_ns);
    c.progress = static_cast<float>(progress.progress());
    c.on_track = progress.on_track();
    c.lap = progress.lap();
    c.progress_known = progress.known();
    c.progress_stamp = ++ws.progress_stamp;
    for (const StationEvent& e : progress.events()) {
        if (ws.queue.size() >= 1024) ws.queue.erase(ws.queue.begin());
        ws.queue.push_back(e);
        const ecs::Entity se = ecs::Entity::from_id(e.key);
        RouteStation* r = w.alive(se) ? w.get<RouteStation>(se) : nullptr;
        if (r == nullptr) continue;
        if (e.kind == StationEventKind::Entered) {
            r->inside = true, ++r->entered, r->late = e.late;
            set_trigger(w, r->target, r->trigger);
        } else if (e.kind == StationEventKind::Left) {
            r->inside = false;
        } else {
            ++r->skipped;
        }
    }
    // the stations' state in their components, so a saved game holds it
    for (const ecs::Entity e : stations) {
        StationPhase phase = StationPhase::Armed;
        std::uint32_t lap = 0;
        RouteStation* r = w.get<RouteStation>(e);
        if (r != nullptr && progress.station(e.id(), phase, lap)) r->inside = phase == StationPhase::Inside, r->done = phase == StationPhase::Done, r->lap = lap;
    }
    progress.add_system_ns(platform::monotonic_ns() - t0);
}

void drive_route(ecs::World& w, const sim::Tick&, void* user) {
    RouteSystemState& st = *static_cast<RouteSystemState*>(user);
    ecs::Entity owner{};
    bool any = false;
    for (ecs::ChunkView& v : st.query->chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r) && (!any || v.entities()[r].id() < owner.id())) owner = v.entities()[r], any = true;
    WorldSession* ws = any || st.active ? find(w, false) : nullptr;
    if (!any) {
        if (st.active && ws != nullptr) {
            if (ws->route != nullptr) ws->route->reset(&ws->session);
            ws->route.reset(), ws->route_key = 0, ws->progress.reset(), ws->track_key = 0;
            show_route(w, owner, true, ws->hidden);
        }
        st.active = false;
        return;
    }
    JAGE_PROFILE_ZONE("ar.route", "ar");
    st.active = true;
    ArRoute& c = *w.get<ArRoute>(owner);
    // another route took over (the one before was disabled): its children come back and the localiser starts again for this one
    if (ws != nullptr && ws->hidden_owner != owner) {
        show_route(w, ws->hidden_owner, true, ws->hidden);
        ws->hidden_owner = owner;
        ws->route_key = 0;
    }
    if (ws == nullptr || ws->session.state() == SessionState::Closed) {
        c.state = RouteState::Searching;
        c.visible = false;
        if (WorldSession* made = find(w, true); made != nullptr) show_route(w, owner, false, made->hidden);
        return;
    }
    const std::uint64_t key = route_key(c);
    if (key != ws->route_key) {
        if (ws->route != nullptr) ws->route->reset(&ws->session);
        ws->route.reset();
        ws->route_key = key;
        ws->progress.reset(), ws->track_key = 0;
        MarkerMap map;
        std::string error;
        const std::string path(schema::intern_text(c.map));
        if (read_marker_map(path, map, error) != Status::Ok) {
            core::emit(core::Severity::Error, "ar", "the route's marker map " + path + " does not read: " + error);
        } else {
            RouteOptions o;
            o.hide_while_not_tracking = c.hide_while_not_tracking, o.ambiguity_ratio = std::max(1.0f, c.ambiguity_ratio), o.commit_yaw_deg = std::max(0.01f, c.commit_yaw_deg);
            o.prior_yaw_deg = std::max(0.0f, c.prior_yaw_deg), o.accept_px = std::max(0.1f, c.accept_px), o.window = std::max(1u, c.window), o.search_after = std::max(1u, c.search_after);
            o.anchors = c.use_anchors;
            o.filter = c.filter, o.min_cutoff_hz = std::max(0.01f, c.min_cutoff_hz), o.beta = std::max(0.0f, c.beta), o.yaw_min_cutoff_hz = std::max(0.01f, c.yaw_min_cutoff_hz);
            o.yaw_beta = std::max(0.0f, c.yaw_beta), o.snap_px = std::max(0.5f, c.snap_px);
            warn_far_content(w, owner, map, path);
            ws->route = std::make_unique<RouteLocaliser>();
            ws->route->configure(std::move(map), o);
        }
    }
    if (ws->route == nullptr) {
        c.state = RouteState::Searching;
        c.visible = false;
        show_route(w, owner, false, ws->hidden);
        return;
    }
    RouteLocaliser& route = *ws->route;
    route.update(ws->session, ws->tracker != nullptr ? ws->tracker->observations() : std::span<const Observation>{});
    c.state = route.state();
    c.visible = route.visible();
    c.measurements = route.stats().measurements;
    c.anchors = route.stats().anchors;
    c.snaps = route.stats().snaps;
    for (const RouteMeasurement& m : route.measurements())
        if (m.accepted) c.residual_px = static_cast<float>(m.rms_px);
    if (route.state() == RouteState::Localised) {
        scene::Transform t = w.has<scene::Transform>(owner) ? *w.get_read<scene::Transform>(owner) : scene::Transform{};
        t.position = route.pose().position;
        t.rotation = route.pose().rotation;
        (void)w.set(owner, t);
    }
    // adding the Transform moved the entity to another archetype: the reference from before points at another row
    drive_track(w, owner, *w.get<ArRoute>(owner), *ws, route, st);
    show_route(w, owner, route.visible(), ws->hidden);
    // the map's markers in view get regions from the tracker's next update on (manual 40, "Marker detection")
    if (ws->tracker != nullptr) {
        route.expected_markers(ws->session.frame(), kPredictRange, st.expected);
        ws->tracker->predict(st.expected);
    }
}

}  // namespace

RouteLocaliser* route_of(ecs::World& world JAGE_LIFETIMEBOUND) {
    WorldSession* ws = find(world, false);
    return ws != nullptr ? ws->route.get() : nullptr;
}

RouteProgress* route_progress_of(ecs::World& world JAGE_LIFETIMEBOUND) {
    WorldSession* ws = find(world, false);
    return ws != nullptr ? ws->progress.get() : nullptr;
}

std::size_t take_station_events(ecs::World& world, std::vector<StationEvent>& out) {
    WorldSession* ws = find(world, false);
    if (ws == nullptr) return 0;
    const std::size_t n = ws->queue.size();
    out.insert(out.end(), ws->queue.begin(), ws->queue.end());
    ws->queue.clear();
    return n;
}

void put_back_station_events(ecs::World& world, std::span<const StationEvent> events) {
    WorldSession* ws = events.empty() ? nullptr : find(world, false);
    if (ws == nullptr) return;
    ws->queue.insert(ws->queue.begin(), events.begin(), events.end());
    if (ws->queue.size() > 1024) ws->queue.erase(ws->queue.begin(), ws->queue.begin() + static_cast<std::ptrdiff_t>(ws->queue.size() - 1024));
}

MarkerTracker* marker_tracker_of(ecs::World& world JAGE_LIFETIMEBOUND) {
    WorldSession* ws = find(world, false);
    return ws != nullptr ? ws->tracker.get() : nullptr;
}

Session* session_of(ecs::World& world JAGE_LIFETIMEBOUND) {
    WorldSession* ws = find(world, false);
    return ws != nullptr && ws->session.state() != SessionState::Closed ? &ws->session : nullptr;
}

Status anchor_entity(ecs::World& world, ecs::Entity entity, const Pose& pose, std::uint64_t trackable) {
    if (!world.alive(entity)) return Status::InvalidArgument;
    Session* session = session_of(world);
    if (session == nullptr) return Status::NotOpen;
    if (const ArAnchor* old = world.get_read<ArAnchor>(entity); old != nullptr) (void)session->remove_anchor(old->anchor);
    std::uint64_t id = 0;
    const Status s = session->create_anchor(pose, trackable, id);
    if (s != Status::Ok) return s;
    if (!world.set(entity, ArAnchor{id, trackable, TrackingState::Tracking})) {
        (void)session->remove_anchor(id);
        return Status::ResourceExhausted;
    }
    scene::Transform t = world.has<scene::Transform>(entity) ? *world.get_read<scene::Transform>(entity) : scene::Transform{};
    t.position = pose.position;
    t.rotation = pose.rotation;
    (void)world.set(entity, t);
    return Status::Ok;
}

Status release_anchor(ecs::World& world, ecs::Entity entity) {
    const ArAnchor* a = world.alive(entity) ? world.get_read<ArAnchor>(entity) : nullptr;
    if (a == nullptr) return Status::NotFound;
    if (Session* session = session_of(world); session != nullptr) (void)session->remove_anchor(a->anchor);
    world.remove(entity, ecs::type_id<ArAnchor>());
    return Status::Ok;
}

Status set_max_exposure_ms(ecs::World& world, float max_exposure_ms) {
    if (!std::isfinite(max_exposure_ms) || max_exposure_ms < 0.0f) return Status::InvalidArgument;
    Session* session = session_of(world);
    if (session == nullptr) return Status::NotOpen;
    const std::int64_t ns = max_exposure_ms > 0.0f
                                ? core::saturate_cast<std::int64_t>(std::round(static_cast<double>(max_exposure_ms) * 1e6))
                                : 0;
    const Status s = session->set_max_exposure_ns(ns);
    if (s != Status::Ok) return s;
    const std::vector<ecs::Entity> owners = enabled_with(world, {ecs::type_id<ArSession>()});
    if (!owners.empty()) {
        if (ArSession* owner = world.get<ArSession>(owners.front()); owner != nullptr)
            owner->max_exposure_ms = max_exposure_ms > 0.0f ? max_exposure_ms : 0.0f;
    }
    return Status::Ok;
}

// The systems leave: the route's hidden children are shown again.
void restore(ecs::World& world) {
    Sessions& all = sessions();
    const std::lock_guard<std::mutex> lock(all.mutex);
    const auto it = all.map.find(&world);
    if (it == all.map.end()) return;
    for (const ecs::Entity e : it->second->hidden)
        if (world.alive(e)) world.set_enabled(e, true);
    it->second->hidden.clear();
}

void release(ecs::World& world) {
    std::unique_ptr<WorldSession> gone;
    {
        Sessions& all = sessions();
        const std::lock_guard<std::mutex> lock(all.mutex);
        const auto it = all.map.find(&world);
        if (it == all.map.end()) return;
        gone = std::move(it->second);
        all.map.erase(it);
    }
}

}  // namespace jage::ar

JAGE_SYSTEM("ar.session", "ar") {
    s.group(jage::schema::SystemGroup::Simulation).order(-1000).writes<ArSession>().doc("opens, pauses, resumes and updates the world's AR session from its ArSession entity (manual 40)");
}
JAGE_SYSTEM("ar.camera", "ar") {
    s.group(jage::schema::SystemGroup::Simulation).order(-990).writes<jage::scene::Transform, ArCamera>().doc("writes the ArCamera entity's Transform and lens from the session's frame (manual 40)");
}
JAGE_SYSTEM("ar.markers", "ar") {
    s.group(jage::schema::SystemGroup::Simulation).order(-984).writes<ArMarkerTracker>().doc("hands each new camera image to the world's marker detector and delivers its observations (manual 40, Marker detection)");
}
JAGE_SYSTEM("ar.route", "ar") {
    s.group(jage::schema::SystemGroup::Simulation).order(-982).writes<jage::scene::Transform, ArRoute, RouteStation>().doc("places the ArRoute entity at the marker map's alignment, hides its children while not localised or not tracking, follows the camera along the route's track and fires its stations (manual 40, Marker map and localisation, Track and stations)");
}
JAGE_SYSTEM("ar.anchors", "ar") {
    s.group(jage::schema::SystemGroup::Simulation).order(-980).writes<jage::scene::Transform, ArAnchor>().doc("moves every ArAnchor entity to its anchor's pose while it tracks (manual 40)");
}

namespace jage::ar {
namespace {
std::shared_ptr<void> attach(sim::Simulation& simulation) {
    using MainFn = void (*)(ecs::World&, const sim::Tick&, void*);
    auto markers = std::make_shared<MarkersState>();
    markers->query = std::make_unique<ecs::Query>(simulation.world(), ecs::QueryDesc{{ecs::type_id<ArMarkerTracker>()}, {}, {}, {}, false});
    auto routes = std::make_shared<RouteSystemState>();
    routes->query = std::make_unique<ecs::Query>(simulation.world(), ecs::QueryDesc{{ecs::type_id<ArRoute>()}, {}, {}, {}, false});
    routes->stations = std::make_unique<ecs::Query>(simulation.world(), ecs::QueryDesc{{ecs::type_id<RouteStation>()}, {}, {}, {}, false});
    const std::pair<std::string_view, MainFn> systems[] = {
        {"ar.session", &drive_session}, {"ar.camera", &place_cameras}, {"ar.markers", &drive_markers}, {"ar.route", &drive_route}, {"ar.anchors", &follow_anchors}};
    for (const auto& [name, fn] : systems) {
        sim::System s = sim::declared(name);
        s.main = fn;
        if (fn == &drive_markers) s.user = markers.get();
        if (fn == &drive_route) s.user = routes.get();
        std::string error;
        if (simulation.add(std::move(s), &error) == sim::kNoSystem) {
            core::emit(core::Severity::Error, "ar", std::string(name) + ": " + error);
            return nullptr;
        }
    }
    return std::shared_ptr<void>(new int(0), [w = &simulation.world(), markers, routes](int* p) {
        restore(*w);
        release(*w);
        delete p;
    });
}
}  // namespace
}  // namespace jage::ar

static const jage::schema::Registration jage_ar_registration{[] { jage::sim::register_world_systems(&jage::ar::attach); }};
static const jage::schema::Registration jage_ar_world_hook{[] { jage::ecs::on_world_destroy(&jage::ar::release); }};
