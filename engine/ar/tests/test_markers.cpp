// jage::ar marker detection: regions, the budget, the handover, recorded detections and the C contract (manual 40, "Marker detection").
#include <algorithm>
#include <atomic>
#include <limits>
#include <bit>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "jage/ar/markers.hpp"
#include "jage/ar/recording.hpp"
#include "jage/ar/ride.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace ar = jage::ar;

extern "C" {
void* contract_detector_open(std::uint32_t abi, void* user);
std::uint32_t contract_detector_detect(void* detector, const JageArDetectorImage* image, JageArDetectorMarker* out, std::uint32_t capacity);
void contract_detector_close(void* detector);
std::uint32_t contract_detector_state(std::uint32_t which);
}

namespace {

constexpr std::int64_t kFrame = 1000000000 / 30;

// The default stations with A3-sized prints (0.3 m), seen through a 640 x 360 image: 16 px edges from about 9 m.
std::shared_ptr<const ar::Recording> station_ride(std::uint32_t frames, bool markers, float shake = 1) {
    ar::RideOptions o;
    o.shake.scale = shake;
    o.frames = frames;
    o.image_width = 640, o.image_height = 360;
    o.view_width = 360, o.view_height = 640;
    o.exposure_ns = 2000000;
    o.supersample = 4;
    o.markers = ar::default_ride_markers();
    for (ar::MarkerPlacement& m : o.markers) m.size = 0.3f;
    if (!markers) o.markers = {{99, 0.3f, {{0, -50, 0}, {0, 0, 0, 1}}}};
    return std::make_shared<const ar::Recording>(ar::synthesize_ride(o));
}

std::vector<ar::MarkerPlacement> station_markers() {
    std::vector<ar::MarkerPlacement> m = ar::default_ride_markers();
    for (ar::MarkerPlacement& p : m) p.size = 0.3f;
    return m;
}

struct Run {
    ar::Session session;
    std::atomic<std::int64_t> clock{1000000000};
    ar::OracleOptions oracle;
    ar::MarkerTracker tracker;
};

void open(Run& run, std::shared_ptr<const ar::Recording> ride) {
    ar::SessionConfig c;
    c.backend = ar::BackendKind::Null;
    c.data = std::move(ride);
    JAGE_CHECK(run.session.open(c) == ar::Status::Ok && run.session.resume() == ar::Status::Ok);
}

// One camera frame per step on the test's clock: the session shows it, the tracker hands it over and (lockstep) delivers what was found.
bool step(Run& run, std::int64_t n) {
    run.clock.store(1000000000 + n * kFrame);
    if (run.session.update(run.clock.load()) != ar::Status::Ok) return false;
    run.tracker.update();
    return run.session.state() == ar::SessionState::Running;
}

bool visible(const ar::MarkerPlacement& m, const ar::Frame& f, float min_edge) {
    ar::Vec2 c[4];
    float edge = 0;
    if (!ar::marker_in_frame(m, f, c, edge) || edge < min_edge) return false;
    for (const ar::Vec2 p : c)
        if (p.x < 1 || p.y < 1 || p.x > static_cast<float>(f.intrinsics.width) - 2 || p.y > static_cast<float>(f.intrinsics.height) - 2) return false;
    return true;
}

// A stand-in detector on the test's clock: marker 1 at a fixed square while it is shown, scans and regions at their own cost, and a
// gate that holds its open and every call while it is shut, 5 s at most.
struct Scripted {
    std::atomic<bool> shown{true}, shut{false}, inside{false}, opened{false};
    std::atomic<std::int64_t>* clock = nullptr;
    std::int64_t scan_ns = 0, region_ns = 0;
    std::atomic<std::uint32_t> scans{0}, regions{0};
};
void hold(Scripted& d) {
    d.inside = true;
    for (const std::int64_t until = jage::platform::monotonic_ns() + 5000000000LL; d.shut;) {
        if (jage::platform::monotonic_ns() > until) d.shut = false;
        else jage::platform::sleep_ns(100000);
    }
    d.inside = false;
}
void* scripted_open(std::uint32_t, void* user) {
    hold(*static_cast<Scripted*>(user));
    static_cast<Scripted*>(user)->opened = true;
    return user;
}
void scripted_close(void*) {}
std::uint32_t scripted_detect(void* state, const JageArDetectorImage* img, JageArDetectorMarker* out, std::uint32_t capacity) {
    Scripted& d = *static_cast<Scripted*>(state);
    hold(d);
    (img->scan != 0 ? d.scans : d.regions) += 1;
    if (d.clock != nullptr) d.clock->fetch_add(img->scan != 0 ? d.scan_ns : d.region_ns);
    if (!d.shown || capacity == 0) return 0;
    const float x0 = 100.0f - static_cast<float>(img->x), y0 = 100.0f - static_cast<float>(img->y);
    if (x0 < 0 || y0 < 0 || x0 + 40 > static_cast<float>(img->width) || y0 + 40 > static_cast<float>(img->height)) return 0;
    out[0] = {};
    out[0].id = 1;
    out[0].margin = 50;
    const float c[8] = {x0, y0 + 40, x0 + 40, y0 + 40, x0 + 40, y0, x0, y0};
    std::copy(c, c + 8, out[0].corners);
    return 1;
}

// Waits on the detector thread, at most 10 s.
template <typename F> bool eventually(F done) {
    for (int i = 0; i < 100000 && !done(); ++i) jage::platform::sleep_ns(100000);
    return done();
}

}  // namespace

// Acceptance: with the oracle stand-in on a shaken ride, a region finds a marker seen before in at least 99 % of the frames that
// show it above size; the regions follow the camera's turn between frames.
JAGE_TEST(markers, regions_find_a_tracked_marker_in_99_percent_of_the_frames_that_show_it) {
    Run run;
    open(run, station_ride(300, true));
    run.oracle.markers = station_markers();
    run.oracle.ns_per_pixel = 14;
    run.oracle.clock = &run.clock;
    ar::TrackerOptions o;
    o.lockstep = true;
    o.clock = &run.clock;
    JAGE_CHECK(run.tracker.start(run.session, ar::oracle_detector(run.oracle), o) == ar::Status::Ok);
    std::set<std::uint32_t> seen;
    std::uint64_t shown = 0, hit = 0, frames = 0, duplicates = 0;
    std::map<std::uint32_t, std::uint64_t> first_visible, first_found;
    for (std::int64_t n = 0; step(run, n); ++n) {
        const ar::Frame& f = run.session.frame();
        if (!f.new_image) continue;
        ++frames;
        std::set<std::uint32_t> found_here;
        for (const ar::RegionResult& rr : run.tracker.region_results())
            if (rr.frame == f.index && rr.hit) found_here.insert(rr.id);
        std::set<std::uint32_t> observed;
        for (const ar::Observation& ob : run.tracker.observations()) {
            if (ob.frame != f.index) continue;
            duplicates += observed.insert(ob.detection.id).second ? 0 : 1;
            first_found.try_emplace(ob.detection.id, f.index);
        }
        for (const ar::MarkerPlacement& m : run.oracle.markers) {
            if (!visible(m, f, run.oracle.min_edge)) continue;
            first_visible.try_emplace(m.id, f.index);
            if (seen.count(m.id) != 0) ++shown, hit += found_here.count(m.id);
        }
        for (const ar::Observation& ob : run.tracker.observations()) seen.insert(ob.detection.id);
    }
    const ar::TrackerStats s = run.tracker.stats();
    run.tracker.stop();
    std::printf("markers: %llu frames, %llu requests, %llu scans, %llu regions; region found the marker in %llu of %llu frames (%.2f %%)\n", static_cast<unsigned long long>(frames),
                static_cast<unsigned long long>(s.requests), static_cast<unsigned long long>(s.scans), static_cast<unsigned long long>(s.regions), static_cast<unsigned long long>(hit),
                static_cast<unsigned long long>(shown), shown > 0 ? 100.0 * static_cast<double>(hit) / static_cast<double>(shown) : 0.0);
    for (const auto& [id, at] : first_visible)
        std::printf("markers: id %u above size at frame %llu, first found at frame %lld\n", id, static_cast<unsigned long long>(at),
                    first_found.count(id) != 0 ? static_cast<long long>(first_found[id]) : -1LL);
    JAGE_CHECK(first_visible.size() >= 4 && shown > 100);
    JAGE_CHECK(static_cast<double>(hit) >= 0.99 * static_cast<double>(shown));
    // a marker the scan and its region both find in one frame is delivered once
    JAGE_CHECK(duplicates == 0);
    // a scan every frame while nothing is tracked, at 10 Hz while something is
    for (const auto& [id, at] : first_visible) JAGE_CHECK(first_found.count(id) != 0 && first_found[id] <= at + 4);
}

// Acceptance: while no marker is tracked the scans take the budget's share of the detector thread within +-10 %, whatever the share.
JAGE_TEST(markers, the_scans_keep_the_budget_within_ten_percent) {
    const std::shared_ptr<const ar::Recording> empty = station_ride(240, false);
    for (const float budget : {0.25f, 0.35f, 0.5f}) {
        Run run;
        open(run, empty);
        run.oracle.ns_per_pixel = 100;  // 23 ms per 640 x 360 scan
        run.oracle.clock = &run.clock;
        ar::TrackerOptions o;
        o.lockstep = true;
        o.clock = &run.clock;
        o.budget = budget;
        JAGE_CHECK(run.tracker.start(run.session, ar::oracle_detector(run.oracle), o) == ar::Status::Ok);
        for (std::int64_t n = 0; step(run, n); ++n) {}
        const ar::TrackerStats s = run.tracker.stats();
        const double share = static_cast<double>(s.busy_ns) / static_cast<double>(s.wall_ns);
        std::printf("markers: budget %.2f, %llu scans in %llu frames, busy share %.3f\n", static_cast<double>(budget), static_cast<unsigned long long>(s.scans),
                    static_cast<unsigned long long>(s.frames), share);
        JAGE_CHECK(std::fabs(share - static_cast<double>(budget)) <= 0.1 * static_cast<double>(budget));
    }
}

// While the detector is held in a scan every update returns and each newer frame supersedes the waiting one; its next scan is of the newest.
JAGE_TEST(markers, a_slow_detector_never_holds_the_frame_thread_and_takes_the_newest_frame) {
    Run run;
    open(run, station_ride(30, false));
    Scripted d;
    ar::TrackerOptions o;
    o.clock = &run.clock;
    o.budget = 1;
    JAGE_CHECK(run.tracker.start(run.session, {&scripted_open, &scripted_detect, &scripted_close, &d, "scripted"}, o) == ar::Status::Ok);
    JAGE_CHECK(eventually([&] { return d.opened.load(); }));
    d.shut = true;
    std::vector<std::uint64_t> index;
    std::int64_t worst = 0;
    const auto timed_step = [&](std::int64_t n) {
        const std::int64_t t0 = jage::platform::monotonic_ns();
        const bool ok = step(run, n);
        worst = std::max(worst, jage::platform::monotonic_ns() - t0);
        index.push_back(run.session.frame().index);
        return ok && run.session.frame().new_image;
    };
    // step 0's scan holds the detector at the gate; steps 1 to 5 each hand a scan over while it is held
    JAGE_CHECK(timed_step(0) && eventually([&] { return d.inside.load() || d.scans > 0; }));
    for (std::int64_t n = 1; n <= 5; ++n) JAGE_CHECK(timed_step(n));
    const bool held = d.inside && d.scans == 0;
    const ar::TrackerStats before = run.tracker.stats();
    d.shut = false;
    JAGE_CHECK(eventually([&] { return run.tracker.stats().scans == 2; }));
    const ar::TrackerStats s = run.tracker.stats();
    // the next update delivers both scans' finds, each with the index of the frame it was of
    JAGE_CHECK(timed_step(6));
    std::vector<std::uint64_t> scanned;
    for (const ar::Observation& ob : run.tracker.observations()) scanned.push_back(ob.frame);
    run.tracker.stop();
    std::printf("markers: held detector: %llu requests, %llu superseded, %llu scans, of frames", static_cast<unsigned long long>(s.requests),
                static_cast<unsigned long long>(s.superseded), static_cast<unsigned long long>(s.scans));
    for (const std::uint64_t f : scanned) std::printf(" %llu", static_cast<unsigned long long>(f));
    std::printf(" (frames %llu to %llu stepped), frame thread worst %.2f ms\n", static_cast<unsigned long long>(index.front()),
                static_cast<unsigned long long>(index[5]), static_cast<double>(worst) / 1e6);
    JAGE_CHECK(held && before.requests == 6 && before.superseded == 4 && before.scans == 0);
    JAGE_CHECK(s.requests == 6 && s.superseded == 4 && s.scans == 2);
    JAGE_CHECK(scanned == (std::vector<std::uint64_t>{index[0], index[5]}));
    // a wait for the held detector would hold an update until its gate opens itself after 5 s
    JAGE_CHECK(jage::test::hang_guard("the frame thread's worst update beside a held detector, a wait for it lasting 5 s", static_cast<double>(worst) / 1e6, 1000, "ms"));
}

// With both slots waiting the newest frame supersedes the older one, and the detector takes the newer of the two.
JAGE_TEST(markers, two_waiting_frames_keep_the_two_newest_and_the_detector_takes_the_newer) {
    Run run;
    open(run, station_ride(30, false));
    Scripted d;
    d.shut = true;
    ar::TrackerOptions o;
    o.clock = &run.clock;
    o.budget = 1;
    JAGE_CHECK(run.tracker.start(run.session, {&scripted_open, &scripted_detect, &scripted_close, &d, "scripted"}, o) == ar::Status::Ok);
    std::vector<std::uint64_t> index;
    // the detector is held in its open: steps 0 and 1 fill both slots, steps 2 and 3 each supersede the older waiting frame
    JAGE_CHECK(eventually([&] { return d.inside.load(); }));
    for (std::int64_t n = 0; n <= 3; ++n) {
        JAGE_CHECK(step(run, n));
        index.push_back(run.session.frame().index);
    }
    d.shut = false;
    JAGE_CHECK(eventually([&] { return run.tracker.stats().scans == 2; }));
    const ar::TrackerStats s = run.tracker.stats();
    JAGE_CHECK(step(run, 4));
    std::vector<std::uint64_t> scanned;
    for (const ar::Observation& ob : run.tracker.observations()) scanned.push_back(ob.frame);
    run.tracker.stop();
    std::printf("markers: two waiting: %llu requests, %llu superseded, scans of frames", static_cast<unsigned long long>(s.requests), static_cast<unsigned long long>(s.superseded));
    for (const std::uint64_t f : scanned) std::printf(" %llu", static_cast<unsigned long long>(f));
    std::printf("\n");
    JAGE_CHECK(s.requests == 4 && s.superseded == 2 && s.scans == 2);
    JAGE_CHECK(scanned == (std::vector<std::uint64_t>{index[3], index[2]}));
}

// Free-running threads (the sanitizer presets watch the interleavings): every request the frame thread did not supersede is scanned.
JAGE_TEST(markers, every_request_not_superseded_is_scanned_on_free_running_threads) {
    Run run;
    open(run, station_ride(90, false));
    Scripted d;
    d.shown = false;
    ar::TrackerOptions o;
    o.clock = &run.clock;
    o.budget = 1;
    JAGE_CHECK(run.tracker.start(run.session, {&scripted_open, &scripted_detect, &scripted_close, &d, "scripted"}, o) == ar::Status::Ok);
    for (std::int64_t n = 0; n < 60 && step(run, n); ++n) {}
    const ar::TrackerStats handed = run.tracker.stats();
    JAGE_CHECK(eventually([&] { return run.tracker.stats().scans == handed.requests - handed.superseded; }));
    const ar::TrackerStats s = run.tracker.stats();
    run.tracker.stop();
    std::printf("markers: free running: %llu requests, %llu superseded, %llu scans\n", static_cast<unsigned long long>(s.requests), static_cast<unsigned long long>(s.superseded),
                static_cast<unsigned long long>(s.scans));
    JAGE_CHECK(s.requests > 0 && s.regions == 0 && s.scans == s.requests - s.superseded);
}

// Acceptance: a replay's recorded detections are delivered at the same frames on every run, and a capture of that replay writes
// them back where they were: the recording's bytes again.
JAGE_TEST(markers, recorded_detections_replay_deterministically_and_their_capture_is_the_same_bytes) {
    ar::RideOptions o;
    o.frames = 30;
    o.image_width = 160, o.image_height = 90;
    o.view_width = 90, o.view_height = 160;
    o.markers = {{4, 1.0f, {{0.6f, 1.2f, -5.0f}, {0, 0, 0, 1}}}, {9, 0.5f, {{-0.4f, 1.0f, -6.0f}, {0, 0, 0, 1}}}};
    o.truth_detections = 8;
    const auto ride = std::make_shared<const ar::Recording>(ar::synthesize_ride(o));
    const std::vector<std::uint8_t> bytes = ar::encode_recording(*ride);
    const jage::test::TempDir path_tmp_1("markers-recorded-capture.jagear", false);
    const std::string& path = path_tmp_1.path();
    std::vector<std::string> runs;
    for (int k = 0; k < 2; ++k) {
        Run run;
        open(run, ride);
        if (k == 1) JAGE_CHECK(run.session.start_capture(path) == ar::Status::Ok);
        JAGE_CHECK(run.tracker.start(run.session, {}, {}) == ar::Status::Ok);
        std::string seen;
        std::int64_t clock = 1000000000;
        while (run.session.state() == ar::SessionState::Running) {
            (void)run.session.update(clock += kFrame / 2);
            run.tracker.update();
            for (const ar::Observation& ob : run.tracker.observations())
                seen += std::to_string(ob.frame) + ":" + std::to_string(ob.detection.id) + ":" + std::to_string(ob.detection.corners[0].x) + " ";
        }
        if (k == 1) JAGE_CHECK(run.session.stop_capture() == ar::Status::Ok);
        runs.push_back(seen);
    }
    std::vector<std::uint8_t> captured;
    JAGE_CHECK(jage::platform::read_file(path, captured));
    (void)jage::platform::remove_file(path);
    std::size_t detections = 0;
    for (const ar::RecordedFrame& f : ride->frames) detections += f.detections.size();
    std::printf("markers: %zu recorded detections, replayed %zu characters twice, capture %zu bytes against %zu\n", detections, runs[0].size(), captured.size(), bytes.size());
    JAGE_CHECK(detections > 20 && !runs[0].empty() && runs[0] == runs[1]);
    JAGE_CHECK(captured == bytes);
}

// The detector C contract: a detector compiled as C opens and closes once on the detector thread, sees each region with its offset in the
// image, and its corners come back in image pixels.
JAGE_TEST(markers, a_detector_written_in_c_plugs_into_the_contract) {
    ar::RideOptions o;
    o.frames = 12;
    o.image_width = 320, o.image_height = 180;
    o.view_width = 180, o.view_height = 320;
    o.shake = {};
    o.yaw = 0;
    o.exposure_ns = 0;
    o.markers = {{7, 0.6f, {{0.4f, 1.2f, -4.0f}, {0, 0, 0, 1}}}};
    o.bitmaps = {{1, 1, {0}}};
    Run run;
    open(run, std::make_shared<const ar::Recording>(ar::synthesize_ride(o)));
    ar::DetectorFunctions c{&contract_detector_open, &contract_detector_detect, &contract_detector_close, nullptr, "contract"};
    ar::TrackerOptions t;
    t.lockstep = true;
    t.clock = &run.clock;
    t.region_margin = 6;
    JAGE_CHECK(run.tracker.start(run.session, c, t) == ar::Status::Ok);
    double worst = 0;
    std::uint64_t in_regions = 0;
    for (std::int64_t n = 0; step(run, n); ++n) {
        const ar::Frame& f = run.session.frame();
        ar::Vec2 truth[4];
        JAGE_CHECK(ar::marker_corners(o.markers[0], f.sensor.physical, f.intrinsics, truth));
        for (const ar::Observation& ob : run.tracker.observations()) {
            if (ob.frame != f.index) continue;
            in_regions += ob.region ? 1 : 0;
            for (int i = 0; i < 4; ++i)
                worst = std::max(worst, std::hypot(static_cast<double>(ob.detection.corners[i].x - truth[i].x), static_cast<double>(ob.detection.corners[i].y - truth[i].y)));
        }
    }
    run.tracker.stop();
    std::printf("markers: C detector opened %u, %u calls, %u pixels, %llu found in regions, corners within %.2f px of the truth\n", contract_detector_state(0), contract_detector_state(1),
                contract_detector_state(2), static_cast<unsigned long long>(in_regions), worst);
    JAGE_CHECK(contract_detector_state(0) == 101 && contract_detector_state(1) >= 12 && in_regions >= 8);
    JAGE_CHECK(worst < 2.5 && contract_detector_state(2) < 12u * 320u * 180u);
}

// The ECS side: an ArMarkerTracker entity starts the world's tracker on its session and removing it stops the thread; without one the system's
// whole cost is its cached query, timed here.
JAGE_TEST(markers, an_ar_marker_tracker_entity_runs_the_tracker_and_a_world_without_one_pays_an_empty_query) {
    ar::link_ar_components();
    ar::RideOptions o;
    o.frames = 30;
    o.image_width = 160, o.image_height = 90;
    o.view_width = 90, o.view_height = 160;
    o.markers = {{4, 1.0f, {{0.6f, 1.2f, -5.0f}, {0, 0, 0, 1}}}};
    o.truth_detections = 8;
    const jage::test::TempDir path_tmp_2("markers-ecs-ride.jagear", false);
    const std::string& path = path_tmp_2.path();
    JAGE_CHECK(ar::write_recording(path, ar::synthesize_ride(o)) == ar::Status::Ok);
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity e = w.create<ar::ArSession>();
    w.get<ar::ArSession>(e)->backend = ar::BackendKind::Null;
    w.get<ar::ArSession>(e)->recording = jage::schema::intern(path);
    sim.run(3);
    JAGE_CHECK(ar::session_of(w) != nullptr && ar::marker_tracker_of(w) == nullptr);
    jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<ar::ArMarkerTracker>()}, {}, {}, {}, false});
    std::uint32_t found = 0;
    const std::int64_t t0 = jage::platform::monotonic_ns();
    for (int i = 0; i < 100000; ++i)
        for (jage::ecs::ChunkView& v : q.chunks()) found += v.count;
    const double per = static_cast<double>(jage::platform::monotonic_ns() - t0) / 100000.0;
    const jage::ecs::Entity t = w.create<ar::ArMarkerTracker>();
    w.get<ar::ArMarkerTracker>(t)->detector = jage::schema::intern("recorded");
    std::uint64_t delivered = 0;
    for (int i = 0; i < 70; ++i) {
        sim.run(1);
        if (const ar::MarkerTracker* mt = ar::marker_tracker_of(w); mt != nullptr) delivered += mt->observations().size();
    }
    const ar::ArMarkerTracker& c = *w.get_read<ar::ArMarkerTracker>(t);
    std::printf("markers: without a tracker the empty query costs %.1f ns per step; with one %llu observations delivered, component says %llu\n", per,
                static_cast<unsigned long long>(delivered), static_cast<unsigned long long>(c.observations));
    JAGE_CHECK(found == 0 && c.running && delivered > 10 && c.observations == delivered);
    // the session closed and opened again: the tracker starts again on the new one
    w.destroy(e);
    sim.run(1);
    JAGE_CHECK(ar::session_of(w) == nullptr && ar::marker_tracker_of(w) == nullptr);
    const jage::ecs::Entity again = w.create<ar::ArSession>();
    w.get<ar::ArSession>(again)->backend = ar::BackendKind::Null;
    w.get<ar::ArSession>(again)->recording = jage::schema::intern(path);
    sim.run(2);
    JAGE_CHECK(ar::marker_tracker_of(w) != nullptr && w.get_read<ar::ArMarkerTracker>(t)->running);
    w.destroy(t);
    sim.run(1);
    JAGE_CHECK(ar::marker_tracker_of(w) == nullptr);
    ar::release(w);
    (void)jage::platform::remove_file(path);
}

// Regions that overdraw the budget while a marker is tracked leave a debt of at most two scans: once the marker is gone the scans start
// again within a few frames instead of repaying every region of the ride.
JAGE_TEST(markers, region_debt_is_capped_so_scans_resume_soon_after_the_markers_go) {
    Run run;
    open(run, station_ride(420, false));
    Scripted d;
    d.clock = &run.clock;
    d.scan_ns = 10000000, d.region_ns = 5000000;  // a region alone is 1.5 times the budget's share of a frame
    ar::TrackerOptions o;
    o.lockstep = true;
    o.clock = &run.clock;
    o.budget = 0.1f;
    JAGE_CHECK(run.tracker.start(run.session, {&scripted_open, &scripted_detect, &scripted_close, &d, "scripted"}, o) == ar::Status::Ok);
    std::int64_t n = 0;
    for (; n < 300 && step(run, n); ++n) {}
    JAGE_CHECK(run.tracker.stats().tracked == 1);
    d.shown = false;
    std::int64_t lost = -1, resumed = -1;
    for (std::uint32_t before = d.scans; n < 420 && step(run, n); ++n) {
        if (lost < 0 && run.tracker.stats().tracked == 0) lost = n;
        if (lost >= 0 && d.scans > before) { resumed = n; break; }
    }
    run.tracker.stop();
    std::printf("markers: marker lost at step %lld, the next scan at step %lld\n", static_cast<long long>(lost), static_cast<long long>(resumed));
    // two 10 ms scans repaid at 0.1 of 33 ms a frame: 6 frames, then the rate cap
    JAGE_CHECK(lost > 0 && resumed > 0 && resumed - lost <= 12);
}

// A scan waiting in its slot that a newer frame supersedes moves to that frame, so a detector slower than the frames still scans.
JAGE_TEST(markers, a_superseded_scan_moves_to_the_newer_frame) {
    Run run;
    open(run, station_ride(30, false));
    Scripted d;
    ar::TrackerOptions o;
    o.clock = &run.clock;
    JAGE_CHECK(run.tracker.start(run.session, {&scripted_open, &scripted_detect, &scripted_close, &d, "scripted"}, o) == ar::Status::Ok);
    JAGE_CHECK(step(run, 0) && eventually([&] { return run.tracker.stats().scans == 1; }));
    d.shut = true;
    JAGE_CHECK(step(run, 1) && run.tracker.stats().tracked == 1 && eventually([&] { return d.inside.load(); }));
    // the region of step 1 holds the detector; step 2's region waits, step 3's scan supersedes it, step 4's region supersedes that
    for (std::int64_t n = 2; n <= 4; ++n) JAGE_CHECK(step(run, n));
    d.shut = false;
    JAGE_CHECK(eventually([&] { return run.tracker.stats().regions >= 2; }));
    const ar::TrackerStats s = run.tracker.stats();
    run.tracker.stop();
    std::printf("markers: %llu requests, %llu superseded, %u scans, %u regions\n", static_cast<unsigned long long>(s.requests), static_cast<unsigned long long>(s.superseded),
                d.scans.load(), d.regions.load());
    JAGE_CHECK(s.superseded == 2 && d.scans == 2);
}

// A detector's marker with a non-finite or far out-of-image value is dropped at the contract, so no region is cut from it and nothing of it is recorded.
JAGE_TEST(markers, a_detectors_non_finite_or_far_off_marker_is_dropped) {
    struct Bad {
        static std::uint32_t detect(void*, const JageArDetectorImage*, JageArDetectorMarker* out, std::uint32_t capacity) {
            if (capacity < 3) return 0;
            out[0] = {}, out[1] = {}, out[2] = {};
            out[0].id = 1, out[0].margin = std::numeric_limits<float>::quiet_NaN();
            out[1].id = 2, out[1].corners[0] = std::numeric_limits<float>::infinity();
            out[2].id = 3, out[2].corners[4] = 1e20f;
            return 3;
        }
    };
    Run run;
    Scripted d;
    open(run, station_ride(6, false));
    ar::TrackerOptions o;
    o.lockstep = true;
    o.clock = &run.clock;
    JAGE_CHECK(run.tracker.start(run.session, {&scripted_open, &Bad::detect, &scripted_close, &d, "bad"}, o) == ar::Status::Ok);
    std::uint64_t delivered = 0;
    for (std::int64_t n = 0; step(run, n); ++n) delivered += run.tracker.observations().size();
    const ar::TrackerStats s = run.tracker.stats();
    run.tracker.stop();
    JAGE_CHECK(delivered == 0 && s.tracked == 0 && s.scans > 0 && s.regions == 0);
    ar::TrackerOptions wild;
    wild.region_scale = std::numeric_limits<float>::infinity();
    JAGE_CHECK(run.tracker.start(run.session, {&scripted_open, &Bad::detect, &scripted_close, &d, "bad"}, wild) == ar::Status::InvalidArgument);
}

// A recorded detection that landed in a later frame's gap is delivered with the index of the frame it was found in; a looped replay
// that steps past the end of a lap still delivers the detections of the frames it skipped.
JAGE_TEST(markers, recorded_detections_name_their_own_frame_and_survive_a_lap_boundary) {
    ar::RideOptions o;
    o.frames = 10;
    o.image_width = 160, o.image_height = 90;
    o.view_width = 90, o.view_height = 160;
    o.markers = {{4, 1.0f, {{0.6f, 1.2f, -5.0f}, {0, 0, 0, 1}}}};
    ar::Recording ride = ar::synthesize_ride(o);
    for (ar::RecordedFrame& f : ride.frames) f.detections.clear();
    ar::Detection late;
    late.frame_timestamp_ns = ride.frames[4].frame.timestamp_ns;
    late.id = 4;
    late.margin = 30;
    ride.frames[5].detections.push_back(late);
    ar::Detection tail = late;
    tail.frame_timestamp_ns = ride.frames[9].frame.timestamp_ns;
    tail.id = 9;
    ride.frames[9].detections.push_back(tail);
    Run run;
    ar::SessionConfig c;
    c.backend = ar::BackendKind::Null;
    c.data = std::make_shared<const ar::Recording>(std::move(ride));
    c.loop = true;
    JAGE_CHECK(run.session.open(c) == ar::Status::Ok && run.session.resume() == ar::Status::Ok);
    JAGE_CHECK(run.tracker.start(run.session, {}, {}) == ar::Status::Ok);
    std::map<std::uint32_t, std::uint64_t> frame_of;
    std::int64_t clock = 1000000000;
    for (int k = 0; k < 11; ++k) {
        (void)run.session.update(clock);
        clock += k < 8 ? kFrame : 2 * kFrame;
        run.tracker.update();
        for (const ar::Observation& ob : run.tracker.observations()) frame_of.try_emplace(ob.detection.id, ob.frame);
    }
    run.tracker.stop();
    JAGE_CHECK(frame_of.count(4) == 1 && frame_of[4] == 5);
    JAGE_CHECK(frame_of.count(9) == 1);
}

// The tracker hands over no region of a camera image whose plane is shorter than its size says.
JAGE_TEST(markers, an_image_shorter_than_its_size_is_not_handed_over) {
    ar::Recording broken = *station_ride(3, false);
    for (ar::RecordedFrame& f : broken.frames) f.luminance.resize(f.luminance.size() / 2);
    Run run;
    open(run, std::make_shared<const ar::Recording>(std::move(broken)));
    run.oracle.clock = &run.clock;
    ar::TrackerOptions o;
    o.lockstep = true;
    o.clock = &run.clock;
    JAGE_CHECK(run.tracker.start(run.session, ar::oracle_detector(run.oracle), o) == ar::Status::Ok);
    for (std::int64_t n = 0; step(run, n); ++n) {}
    const ar::TrackerStats s = run.tracker.stats();
    run.tracker.stop();
    JAGE_CHECK(s.frames > 0 && s.requests == 0);
}

// An ArMarkerTracker in lockstep runs on the simulation's clock: two runs of the same ride give the same counts and the same busy share.
JAGE_TEST(markers, a_lockstep_tracker_entity_gives_the_same_numbers_on_every_run) {
    ar::link_ar_components();
    const jage::test::TempDir dir("markers-lockstep");
    const std::string ride = dir.child("ride.jagear"), list = dir.child("list.json");
    JAGE_CHECK(ar::write_recording(ride, *station_ride(90, true)) == ar::Status::Ok);
    JAGE_CHECK(jage::platform::write_text(list, ar::marker_list_json(station_markers())));
    const auto run = [&] {
        jage::ecs::World w;
        jage::sim::Simulation sim(w, 30);
        const jage::ecs::Entity e = w.create<ar::ArSession>();
        w.get<ar::ArSession>(e)->backend = ar::BackendKind::Null;
        w.get<ar::ArSession>(e)->recording = jage::schema::intern(ride);
        const jage::ecs::Entity t = w.create<ar::ArMarkerTracker>();
        ar::ArMarkerTracker& c = *w.get<ar::ArMarkerTracker>(t);
        c.detector = jage::schema::intern("oracle");
        c.markers = jage::schema::intern(list);
        c.oracle_ns_per_pixel = 50;
        c.lockstep = true;
        sim.run(80);
        const ar::ArMarkerTracker out = *w.get_read<ar::ArMarkerTracker>(t);
        ar::release(w);
        return out;
    };
    const ar::ArMarkerTracker a = run(), b = run();
    std::printf("markers: lockstep entity: %llu requests, %llu observations, busy share %.6f and %.6f\n", static_cast<unsigned long long>(a.requests),
                static_cast<unsigned long long>(a.observations), static_cast<double>(a.busy_share), static_cast<double>(b.busy_share));
    JAGE_CHECK(a.running && a.requests > 10 && a.observations > 0);
    JAGE_CHECK(a.requests == b.requests && a.observations == b.observations && a.tracked == b.tracked && std::bit_cast<std::uint32_t>(a.busy_share) == std::bit_cast<std::uint32_t>(b.busy_share));
    (void)jage::platform::remove_file(ride);
    (void)jage::platform::remove_file(list);
}

// The regions follow the camera's turn between frames (K R K^-1): under six times the default shake (up to about 22 px a frame) a region
// still finds its marker in 99 % of the frames that show it; without the turn it found 92.7 %.
JAGE_TEST(markers, regions_follow_the_camera_turn_between_frames) {
    Run run;
    open(run, station_ride(300, true, 6));
    run.oracle.markers = station_markers();
    run.oracle.ns_per_pixel = 14;
    run.oracle.clock = &run.clock;
    ar::TrackerOptions o;
    o.lockstep = true;
    o.clock = &run.clock;
    JAGE_CHECK(run.tracker.start(run.session, ar::oracle_detector(run.oracle), o) == ar::Status::Ok);
    std::set<std::uint32_t> seen;
    std::uint64_t shown = 0, hit = 0;
    for (std::int64_t n = 0; step(run, n); ++n) {
        const ar::Frame& f = run.session.frame();
        if (!f.new_image) continue;
        std::set<std::uint32_t> found_here;
        for (const ar::RegionResult& rr : run.tracker.region_results())
            if (rr.frame == f.index && rr.hit) found_here.insert(rr.id);
        for (const ar::MarkerPlacement& m : run.oracle.markers)
            if (visible(m, f, run.oracle.min_edge) && seen.count(m.id) != 0) ++shown, hit += found_here.count(m.id);
        for (const ar::Observation& ob : run.tracker.observations()) seen.insert(ob.detection.id);
    }
    run.tracker.stop();
    std::printf("markers: six times the shake: region found the marker in %llu of %llu frames\n", static_cast<unsigned long long>(hit), static_cast<unsigned long long>(shown));
    JAGE_CHECK(shown > 100 && static_cast<double>(hit) >= 0.99 * static_cast<double>(shown));
}
