// Route track and stations (manual 40, "Track and stations"): progress along a spline in the route frame and station triggers.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "jage/ar/recording.hpp"
#include "jage/ar/ride.hpp"
#include "jage/ar/route.hpp"
#include "jage/ar/track.hpp"
#include "jage/core/detmath.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/test.hpp"

namespace ar = jage::ar;

namespace {

constexpr double kPi = 3.14159265358979323846;

jage::spline::Curve straight(double length, double height) {
    const jage::spline::Vec3d p[] = {{0, height, 0}, {0, height, -length / 2}, {0, height, -length}};
    return jage::spline::Curve::build(p, false);
}

struct Fired {
    ar::StationEvent event;
    double truth = 0;  // the camera's true distance at the event's frame
};

struct TrackRun {
    std::vector<Fired> events;
    std::uint64_t updates = 0, decreases = 0, steps = 0;
    double update_us = 0, system_us = 0, worst_drop = 0;  // worst_drop: the largest fall below an earlier peak
};

// A ride through the ECS: session, recorded detections in lockstep, the route with the truth map, a straight track along the ride and the stations.
TrackRun run(const ar::RideOptions& o, const std::vector<ar::RouteStation>& stations, float reverse_m = 0.5f) {
    ar::link_ar_components();
    const std::string ride = "track-ride.jagear", map = "track-map.json";
    JAGE_CHECK(ar::write_recording(ride, ar::synthesize_ride(o)) == ar::Status::Ok);
    JAGE_CHECK(jage::platform::write_text(map, ar::marker_list_json(o.markers)));
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity e = w.create<ar::ArSession>();
    w.get<ar::ArSession>(e)->backend = ar::BackendKind::Null;
    w.get<ar::ArSession>(e)->recording = jage::schema::intern(ride);
    const jage::ecs::Entity t = w.create<ar::ArMarkerTracker>();
    w.get<ar::ArMarkerTracker>(t)->detector = jage::schema::intern("recorded");
    w.get<ar::ArMarkerTracker>(t)->lockstep = true;
    const jage::ecs::Entity track = w.create<jage::spline::Spline>();
    jage::spline::Spline& sp = *w.get<jage::spline::Spline>(track);
    for (const float z : {0.0f, -50.0f, -100.0f, -150.0f}) sp.points.push_back({0, o.height, z});
    const jage::ecs::Entity route = w.create<ar::ArRoute, jage::scene::Transform>();
    w.get<ar::ArRoute>(route)->map = jage::schema::intern(map);
    w.get<ar::ArRoute>(route)->track = {track.id()};
    w.get<ar::ArRoute>(route)->reverse_m = reverse_m;
    // children of the route, as the editor makes them: the route hides them with its content
    for (const ar::RouteStation& s : stations) {
        const jage::ecs::Entity st = w.create<ar::RouteStation>();
        *w.get<ar::RouteStation>(st) = s;
        JAGE_CHECK(jage::ecs::set_parent(w, st, route));
    }
    TrackRun r;
    double last = -1, peak = 0;
    bool known = false;
    while ((r.steps == 0 || (ar::session_of(w) != nullptr && ar::session_of(w)->state() == ar::SessionState::Running)) && r.steps < 20000) {
        sim.run(1);
        ++r.steps;
        const ar::RouteProgress* p = ar::route_progress_of(w);
        JAGE_CHECK(p != nullptr);
        if (p == nullptr) break;
        for (const ar::StationEvent& ev : p->events())
            r.events.push_back({ev, ar::ride_distance(o, static_cast<double>(ev.timestamp_ns - 1000000000) / 1e9)});
        const ar::ArRoute& c = *w.get_read<ar::ArRoute>(route);
        if (c.on_track) {
            const double now = static_cast<double>(c.progress);
            if (known && now < last) ++r.decreases;
            peak = known ? std::max(peak, now) : now;
            r.worst_drop = std::max(r.worst_drop, peak - now);
            last = now, known = true;
        }
        r.updates = p->updates();
        r.update_us = p->updates() > 0 ? static_cast<double>(p->update_ns()) / static_cast<double>(p->updates()) / 1000 : 0;
        r.system_us = p->updates() > 0 ? static_cast<double>(p->system_ns()) / static_cast<double>(p->updates()) / 1000 : 0;
    }
    ar::release(w);
    (void)jage::platform::remove_file(ride);
    (void)jage::platform::remove_file(map);
    return r;
}

ar::RouteStation station(float start, float length = 2, float rearm_m = 20) {
    ar::RouteStation s;
    s.start = start, s.length = length, s.rearm_m = rearm_m;
    return s;
}

}  // namespace

// Acceptance: on a ride with 1 % drift, shake, corner and pose noise and two tracking losses, each station fires within 0.3 m
// of its arc length; one passed in a short loss fires once on recovery, marked late; one passed beyond late_m in a long loss is skipped.
JAGE_TEST(track, stations_fire_within_three_decimetres_of_their_arc_length_on_a_drifting_shaken_ride_with_losses) {
    ar::RideOptions o;
    o.frames = 900;
    o.images = false;
    o.truth_detections = 16;
    o.markers = ar::route_markers(10, 20, 15);
    o.world.drift = {0.0303f, 0, 0.0175f};
    o.world.detection_noise_px = 0.3f;
    o.world.pose_noise_m = 0.0005f;
    o.world.pose_noise_deg = 0.02f;
    o.world.lost = {{10.0f, 11.5f}, {20.0f, 22.5f}};
    const std::vector<float> starts = {12, 25, 37, 50, 64, 72, 90};
    std::vector<ar::RouteStation> stations;
    for (const float s : starts) stations.push_back(station(s));
    const TrackRun r = run(o, stations);
    // the station entities were made in order, so their keys sort as the list
    std::vector<std::uint64_t> keys;
    for (const Fired& f : r.events)
        if (std::find(keys.begin(), keys.end(), f.event.key) == keys.end()) keys.push_back(f.event.key);
    std::sort(keys.begin(), keys.end());
    double worst = 0;
    std::size_t entered = 0, late = 0, skipped = 0;
    std::vector<std::size_t> fired(starts.size(), 0);
    for (const Fired& f : r.events) {
        const ar::StationEvent& e = f.event;
        const std::size_t k = static_cast<std::size_t>(std::find(keys.begin(), keys.end(), e.key) - keys.begin());
        if (k >= starts.size() || keys.size() != starts.size()) continue;
        const double start = static_cast<double>(starts[k]);
        if (e.kind == ar::StationEventKind::Skipped) {
            ++skipped, ++fired[k];
            std::printf("track: station %.0f m skipped at %.2f m (truth %.2f m)\n", start, e.progress, f.truth);
            JAGE_CHECK(starts[k] == 72 && e.late && e.progress - start > 5);
            continue;
        }
        if (e.kind != ar::StationEventKind::Entered) continue;
        ++entered, ++fired[k];
        if (e.late) {
            ++late;
            std::printf("track: station %.0f m entered late at %.2f m (truth %.2f m)\n", start, e.progress, f.truth);
            JAGE_CHECK(starts[k] == 37 && e.progress - start <= 5);
            continue;
        }
        const double err = f.truth - start;
        worst = std::max(worst, std::fabs(err));
        std::printf("track: station %.0f m entered at truth %.3f m (error %+.3f m, progress %.3f)\n", start, f.truth, err, e.progress);
    }
    std::printf("track: %zu entered on time, %zu late, %zu skipped, worst %.3f m; %llu steps, progress %.2f us and the system's track work %.2f us per step, progress went back %llu times\n",
                entered - late, late, skipped, worst, static_cast<unsigned long long>(r.updates), r.update_us, r.system_us, static_cast<unsigned long long>(r.decreases));
    JAGE_CHECK(keys.size() == starts.size());
    for (const std::size_t n : fired) JAGE_CHECK(n == 1);
    JAGE_CHECK(entered == starts.size() - 1 && late == 1 && skipped == 1);
    JAGE_CHECK(worst <= 0.3);
    JAGE_CHECK(r.decreases == 0);
}

// Acceptance: the vehicle stops inside a station, rolls back 6 m and passes again: every station fires once; one with a
// re-arm distance shorter than the roll-back fires again, as its rule says.
JAGE_TEST(track, a_stop_and_roll_back_never_fires_a_station_twice_unless_it_rearms) {
    ar::RideOptions o;
    o.frames = 720;
    o.images = false;
    o.truth_detections = 16;
    o.markers = ar::route_markers(4, 20, 15);
    o.world.detection_noise_px = 0.3f;
    o.travel = {0, 0, 8, 28, 10, 30, 12, 30, 15, 24, 16, 24, 24, 52};
    std::vector<ar::RouteStation> stations = {station(20), station(27, 2), station(29, 4), station(26.5f, 1, 1), station(40)};
    const TrackRun r = run(o, stations);
    // the station entities were made in order, so their keys sort as the list
    std::vector<std::size_t> entered(stations.size(), 0), left(stations.size(), 0);
    std::vector<std::uint64_t> keys;
    for (const Fired& f : r.events)
        if (std::find(keys.begin(), keys.end(), f.event.key) == keys.end()) keys.push_back(f.event.key);
    std::sort(keys.begin(), keys.end());
    for (const Fired& f : r.events) {
        const std::size_t k = static_cast<std::size_t>(std::find(keys.begin(), keys.end(), f.event.key) - keys.begin());
        if (k >= stations.size()) continue;
        if (f.event.kind == ar::StationEventKind::Entered) ++entered[k];
        if (f.event.kind == ar::StationEventKind::Left) ++left[k];
        std::printf("track: station %.1f m %s at %.2f m (truth %.2f m)\n", static_cast<double>(stations[k].start), f.event.kind == ar::StationEventKind::Entered ? "entered" : f.event.kind == ar::StationEventKind::Left ? "left" : "skipped",
                    f.event.progress, f.truth);
    }
    std::printf("track: roll-back ride %zu events, progress went back at %llu steps, %.2f m below its peak at most\n", r.events.size(), static_cast<unsigned long long>(r.decreases), r.worst_drop);
    JAGE_CHECK(keys.size() == stations.size());
    JAGE_CHECK(entered[0] == 1 && entered[1] == 1 && entered[2] == 1 && entered[4] == 1);
    JAGE_CHECK(left[0] == 1 && left[1] == 1 && left[2] == 1 && left[4] == 1);
    JAGE_CHECK(entered[3] == 2);
    JAGE_CHECK(r.worst_drop > 4 && r.worst_drop < 6.5);
}

// Progress under jitter is monotonic with the backlash, and a camera hovering at a start fires it once; without the backlash it goes back.
JAGE_TEST(track, progress_is_monotonic_under_jitter_and_a_hovering_camera_fires_once) {
    const jage::spline::Curve c = straight(100, 1.2);
    auto drive = [&](float reverse_m, std::size_t& decreases, std::size_t& entered) {
        ar::RouteProgress p;
        ar::ProgressOptions po;
        po.reverse_m = reverse_m;
        p.configure(c, po);
        const ar::StationSpec st[] = {{7, 20, 1, 5, 20}};
        p.set_stations(st);
        decreases = entered = 0;
        double last = 0;
        std::uint64_t state = 0x9e3779b97f4a7c15ull;
        for (int i = 0; i < 3000; ++i) {
            state = state * 6364136223846793005ull + 1442695040888963407ull;
            const double jitter = (static_cast<double>(state >> 11) / 9007199254740992.0 - 0.5) * 0.4;
            // forward to 20 m, hover at the start for 2000 steps, then on
            const double along = i < 500 ? 0.04 * i : i < 2500 ? 20 : 20 + 0.04 * (i - 2500);
            p.update(true, {0.05f, 1.2f, static_cast<float>(-(along + jitter))}, i);
            if (i > 0 && p.progress() < last) ++decreases;
            last = p.progress();
            for (const ar::StationEvent& e : p.events()) entered += e.kind == ar::StationEventKind::Entered ? 1 : 0;
        }
    };
    std::size_t dec = 0, ent = 0, raw_dec = 0, raw_ent = 0;
    drive(0.5f, dec, ent);
    drive(0, raw_dec, raw_ent);
    std::printf("track: jitter of 0.4 m: with the backlash %zu decreases and %zu entries, without it %zu decreases\n", dec, ent, raw_dec);
    JAGE_CHECK(dec == 0 && ent == 1 && raw_dec > 100);
}

// A closed track fires its station once per lap; the lap and the unwrapped progress count on.
JAGE_TEST(track, a_closed_track_fires_once_per_lap) {
    std::vector<jage::spline::Vec3d> ring;
    for (int i = 0; i < 16; ++i) {
        double s = 0, co = 0;
        jage::core::detmath::sincos(2 * kPi * i / 16, s, co);
        ring.push_back({10 * co, 0, 10 * s});
    }
    const jage::spline::Curve c = jage::spline::Curve::build(ring, true);
    ar::RouteProgress p;
    p.configure(c, {});
    const ar::StationSpec st[] = {{3, 5, 1, 5, 20}};
    p.set_stations(st);
    std::vector<std::uint32_t> laps;
    for (int i = 0; i <= 2000; ++i) {
        double s = 0, co = 0;
        jage::core::detmath::sincos(2 * kPi * 2.5 * i / 2000, s, co);
        p.update(true, {static_cast<float>(10.2 * co), 0, static_cast<float>(10.2 * s)}, i);
        for (const ar::StationEvent& e : p.events())
            if (e.kind == ar::StationEventKind::Entered) laps.push_back(e.lap);
    }
    std::printf("track: ring of %.2f m, progress %.2f m after 2.5 laps, lap %u, entries %zu\n", c.length(), p.progress(), p.lap(), laps.size());
    JAGE_CHECK(laps.size() == 3 && laps[0] == 0 && laps[1] == 1 && laps[2] == 2 && p.lap() == 2);
    JAGE_CHECK(std::fabs(p.progress() - 2.5 * c.length()) < 0.5);
    // localised first in the loop's second half: the progress starts there, and a station ahead on that lap fires on it
    ar::RouteProgress q;
    q.configure(c, {});
    const ar::StationSpec ahead[] = {{4, static_cast<float>(0.8 * c.length()), 1, 5, 20}};
    q.set_stations(ahead);
    double first = -1;
    std::size_t fired = 0;
    for (int i = 0; i <= 400; ++i) {
        double s = 0, co = 0;
        jage::core::detmath::sincos(2 * kPi * (0.6 + 0.3 * i / 400.0), s, co);
        q.update(true, {static_cast<float>(10.2 * co), 0, static_cast<float>(10.2 * s)}, i);
        if (first < 0) first = q.progress();
        for (const ar::StationEvent& e : q.events()) fired += e.kind == ar::StationEventKind::Entered && e.lap == 0 ? 1 : 0;
    }
    std::printf("track: localised at %.2f m of the ring, station at %.2f m fired %zu times\n", first, 0.8 * c.length(), fired);
    JAGE_CHECK(first > 0.5 * c.length() && first < 0.7 * c.length() && fired == 1);
}

// A station kept across set_stations keeps its state; one added behind the progress is done, one moved ahead of it fires.
JAGE_TEST(track, set_stations_keeps_the_state_of_kept_keys) {
    ar::RouteProgress p;
    p.configure(straight(50, 0), {});
    const ar::StationSpec a[] = {{1, 5, 1, 5, 20}, {2, 30, 1, 5, 20}};
    p.set_stations(a);
    std::size_t entered = 0;
    for (int i = 0; i <= 100; ++i) {
        p.update(true, {0, 0, -0.1f * static_cast<float>(i)}, i);
        for (const ar::StationEvent& e : p.events()) entered += e.kind == ar::StationEventKind::Entered ? 1 : 0;
    }
    p.set_stations(a);
    p.update(true, {0, 0, -10.05f}, 101);
    for (const ar::StationEvent& e : p.events()) entered += e.kind == ar::StationEventKind::Entered ? 1 : 0;
    JAGE_CHECK(entered == 1);
    // added behind the progress: done; station 1 moved ahead of it: armed again
    const ar::StationSpec b[] = {{1, 12, 1, 5, 20}, {2, 30, 1, 5, 20}, {3, 4, 1, 5, 20}};
    p.set_stations(b);
    std::vector<std::uint64_t> keys;
    for (int i = 101; i <= 130; ++i) {
        p.update(true, {0, 0, -0.1f * static_cast<float>(i)}, i);
        for (const ar::StationEvent& e : p.events())
            if (e.kind == ar::StationEventKind::Entered) keys.push_back(e.key);
    }
    JAGE_CHECK(keys.size() == 1 && keys[0] == 1);
}

// Review of R7 and R8: the station rules at the edges.

namespace {

std::vector<ar::StationEvent> events_of(ar::RouteProgress& p, double z, std::int64_t t) {
    p.update(true, {0, 0, static_cast<float>(-z)}, t);
    return {p.events().begin(), p.events().end()};
}

std::size_t count(const std::vector<ar::StationEvent>& all, ar::StationEventKind kind) {
    return static_cast<std::size_t>(std::count_if(all.begin(), all.end(), [kind](const ar::StationEvent& e) { return e.kind == kind; }));
}

}  // namespace

// The app suspended at 20 m (no update at all) and resumed at 28 m: a station at 21 m passed meanwhile is a recovery, skipped beyond late_m.
JAGE_TEST(track, a_suspension_without_a_hidden_update_is_a_recovery) {
    ar::RouteProgress p;
    p.configure(straight(50, 0), {});
    const ar::StationSpec st[] = {{1, 21, 1, 5, 20}, {2, 24, 1, 5, 20}};
    p.set_stations(st);
    std::vector<ar::StationEvent> all;
    for (int i = 0; i <= 600; ++i) {
        const std::vector<ar::StationEvent> e = events_of(p, i / 30.0, static_cast<std::int64_t>(i) * 33333333);
        all.insert(all.end(), e.begin(), e.end());
    }
    const std::vector<ar::StationEvent> after = events_of(p, 28, 600LL * 33333333 + 5000000000LL);
    all.insert(all.end(), after.begin(), after.end());
    std::size_t entered = 0, skipped = 0, late_entered = 0;
    for (const ar::StationEvent& e : all) entered += e.kind == ar::StationEventKind::Entered ? 1 : 0, skipped += e.kind == ar::StationEventKind::Skipped ? 1 : 0, late_entered += e.kind == ar::StationEventKind::Entered && e.late ? 1 : 0;
    std::printf("track: resumed 5 s later 8 m on: %zu entered (%zu late), %zu skipped\n", entered, late_entered, skipped);
    JAGE_CHECK(skipped == 1 && entered == 1 && late_entered == 1);
}

// Moving a closed track's passed station ahead of the progress re-arms it on this lap; moving an occupied one emits Left first.
JAGE_TEST(track, moving_a_station_ahead_rearms_it_on_this_lap_and_an_occupied_one_is_left_first) {
    std::vector<jage::spline::Vec3d> ring;
    for (int i = 0; i < 16; ++i) {
        double s = 0, co = 0;
        jage::core::detmath::sincos(2 * kPi * i / 16, s, co);
        ring.push_back({10 * co, 0, 10 * s});
    }
    const jage::spline::Curve c = jage::spline::Curve::build(ring, true);
    ar::RouteProgress p;
    p.configure(c, {});
    ar::StationSpec spec[] = {{1, 5, 1, 5, 20}};
    p.set_stations(spec);
    auto at = [&](double s, std::int64_t t) {
        double sn = 0, co = 0;
        jage::core::detmath::sincos(2 * kPi * s / c.length(), sn, co);
        p.update(true, {static_cast<float>(10.2 * co), 0, static_cast<float>(10.2 * sn)}, t);
        return std::vector<ar::StationEvent>(p.events().begin(), p.events().end());
    };
    std::vector<ar::StationEvent> all;
    std::int64_t t = 0;
    for (double s = 0; s <= 10; s += 0.1, t += 33333333) {
        const auto e = at(s, t);
        all.insert(all.end(), e.begin(), e.end());
    }
    spec[0].start = 20;
    p.set_stations(spec);
    std::size_t fired_ahead = 0;
    double fired_at = -1;
    for (double s = 10; s <= 25; s += 0.1, t += 33333333)
        for (const ar::StationEvent& e : at(s, t))
            if (e.kind == ar::StationEventKind::Entered) ++fired_ahead, fired_at = e.progress;
    // an open track: inside at 15 m of a window from 10 to 20 m, its start moved behind (to 5) and ahead (to 30)
    ar::RouteProgress q;
    q.configure(straight(50, 0), {});
    ar::StationSpec w[] = {{7, 10, 10, 5, 20}};
    q.set_stations(w);
    std::vector<ar::StationEvent> open;
    std::int64_t u = 0;
    for (double z = 0; z <= 15; z += 0.1, u += 33333333) {
        const auto e = events_of(q, z, u);
        open.insert(open.end(), e.begin(), e.end());
    }
    w[0].start = 5;
    q.set_stations(w);
    const auto behind = events_of(q, 15.05, u += 33333333);
    ar::StationPhase phase = ar::StationPhase::Armed;
    std::uint32_t lap = 0;
    const bool known = q.station(7, phase, lap);
    std::printf("track: closed: moved ahead of the progress, entered %zu times at %.2f m; open: moved behind while inside, %zu left, then %s\n", fired_ahead, fired_at,
                count(behind, ar::StationEventKind::Left), phase == ar::StationPhase::Done ? "done" : "not done");
    JAGE_CHECK(fired_ahead == 1 && fired_at >= 20 && fired_at < 21);
    JAGE_CHECK(count(open, ar::StationEventKind::Entered) == 1 && count(behind, ar::StationEventKind::Left) == 1 && known && phase == ar::StationPhase::Done);
    w[0].start = 30;
    q.set_stations(w);
    std::vector<ar::StationEvent> ahead;
    for (double z = 15.1; z <= 32; z += 0.1, u += 33333333) {
        const auto e = events_of(q, z, u);
        ahead.insert(ahead.end(), e.begin(), e.end());
    }
    JAGE_CHECK(count(ahead, ar::StationEventKind::Entered) == 1 && count(ahead, ar::StationEventKind::Left) == 0);
}

// A window that ends at an open track's end is left there, though the progress stops at the end and never passes it.
JAGE_TEST(track, a_window_ending_at_an_open_tracks_end_is_left) {
    ar::RouteProgress p;
    p.configure(straight(100, 0), {});
    const ar::StationSpec st[] = {{1, 90, 10, 5, 20}};
    p.set_stations(st);
    std::vector<ar::StationEvent> all;
    for (int i = 0; i <= 1100; ++i) {
        const auto e = events_of(p, i / 10.0, static_cast<std::int64_t>(i) * 33333333);
        all.insert(all.end(), e.begin(), e.end());
    }
    std::printf("track: a window to the end of a 100 m track: progress %.2f m, %zu entered, %zu left\n", p.progress(), count(all, ar::StationEventKind::Entered), count(all, ar::StationEventKind::Left));
    JAGE_CHECK(count(all, ar::StationEventKind::Entered) == 1 && count(all, ar::StationEventKind::Left) == 1);
}

// A track whose length a float cannot sample (1e20 m) is sampled at the cap, never through an out-of-range conversion.
JAGE_TEST(track, a_track_of_absurd_length_is_sampled_at_the_cap) {
    ar::RouteProgress p;
    const jage::spline::Vec3d far[] = {{0, 0, 0}, {0, 0, -1e20}};
    p.configure(jage::spline::Curve::build(far, false), {});
    double d = 0;
    const double s = p.project({0, 0, -5e19f}, 0, 0, d);
    std::printf("track: a 1e20 m track: length %.3g m, a point half way projects to %.3g m\n", p.length(), s);
    JAGE_CHECK(p.length() > 9e19 && std::isfinite(s));
}

namespace {

struct RouteWorld {
    jage::ecs::World w;
    jage::sim::Simulation sim{w, 60};
    jage::ecs::Entity route{}, other{};
    std::vector<jage::ecs::Entity> stations;
};

// The run() world: session on a recording, recorded detections in lockstep, a straight track and the stations as children of the route.
void populate(RouteWorld& rw, const std::string& ride, const std::string& map, float height, const std::vector<ar::RouteStation>& stations, bool transform) {
    jage::ecs::World& w = rw.w;
    const jage::ecs::Entity e = w.create<ar::ArSession>();
    w.get<ar::ArSession>(e)->backend = ar::BackendKind::Null;
    w.get<ar::ArSession>(e)->recording = jage::schema::intern(ride);
    const jage::ecs::Entity t = w.create<ar::ArMarkerTracker>();
    w.get<ar::ArMarkerTracker>(t)->detector = jage::schema::intern("recorded");
    w.get<ar::ArMarkerTracker>(t)->lockstep = true;
    auto track = [&]() {
        const jage::ecs::Entity tr = w.create<jage::spline::Spline>();
        for (const float z : {0.0f, -50.0f, -100.0f, -150.0f}) w.get<jage::spline::Spline>(tr)->points.push_back({0, height, z});
        return tr;
    };
    auto route = [&]() {
        const jage::ecs::Entity r = transform ? w.create<ar::ArRoute, jage::scene::Transform>() : w.create<ar::ArRoute>();
        w.get<ar::ArRoute>(r)->map = jage::schema::intern(map);
        return r;
    };
    rw.route = route();
    w.get<ar::ArRoute>(rw.route)->track = {track().id()};
    for (const ar::RouteStation& s : stations) {
        const jage::ecs::Entity st = w.create<ar::RouteStation>();
        *w.get<ar::RouteStation>(st) = s;
        JAGE_CHECK(jage::ecs::set_parent(w, st, rw.route));
        rw.stations.push_back(st);
    }
}

// Steps until the session ends or until stop says so; the stations' events by station.
std::vector<std::pair<std::size_t, ar::StationEvent>> step(RouteWorld& rw, const std::function<bool()>& stop) {
    std::vector<std::pair<std::size_t, ar::StationEvent>> out;
    for (int n = 0; n < 20000; ++n) {
        rw.sim.run(1);
        if (const ar::RouteProgress* p = ar::route_progress_of(rw.w); p != nullptr)
            for (const ar::StationEvent& e : p->events())
                for (std::size_t k = 0; k < rw.stations.size(); ++k)
                    if (rw.stations[k].id() == e.key) out.emplace_back(k, e);
        if (stop()) break;
        if (n > 0 && (ar::session_of(rw.w) == nullptr || ar::session_of(rw.w)->state() != ar::SessionState::Running)) break;
    }
    return out;
}

}  // namespace

// A route entity without a Transform: localising adds one, which moves the entity to another archetype; the track work of that step still
// reads and writes this route, never the one that took its old row.
JAGE_TEST(track, a_route_without_a_transform_keeps_its_own_track_when_localising_adds_one) {
    ar::link_ar_components();
    ar::RideOptions o;
    o.frames = 300;
    o.images = false;
    o.truth_detections = 16;
    o.markers = ar::route_markers(10, 20, 15);
    const std::string ride = "track-notransform.jagear", map = "track-notransform.json";
    JAGE_CHECK(ar::write_recording(ride, ar::synthesize_ride(o)) == ar::Status::Ok);
    JAGE_CHECK(jage::platform::write_text(map, ar::marker_list_json(o.markers)));
    {
        RouteWorld rw;
        populate(rw, ride, map, o.height, {station(20)}, false);
        // a second route in the same archetype, later in id order: the one that takes the first one's row when a Transform moves it out
        rw.other = rw.w.create<ar::ArRoute>();
        rw.w.get<ar::ArRoute>(rw.other)->map = jage::schema::intern(map);
        // with a track of its own, so a step that took its row for the first route's would follow it
        const jage::ecs::Entity track = rw.w.create<jage::spline::Spline>();
        for (const float z : {0.0f, -60.0f, -120.0f}) rw.w.get<jage::spline::Spline>(track)->points.push_back({0.5f, o.height, z});
        rw.w.get<ar::ArRoute>(rw.other)->track = {track.id()};
        // and a child, so both route entities share one archetype (the parent's Children with ArRoute)
        JAGE_CHECK(jage::ecs::set_parent(rw.w, rw.w.create<jage::scene::Transform>(), rw.other));
        const auto events = step(rw, [] { return false; });
        const ar::ArRoute& first = *rw.w.get_read<ar::ArRoute>(rw.route);
        const ar::ArRoute& second = *rw.w.get_read<ar::ArRoute>(rw.other);
        std::printf("track: first route progress %.2f m, %zu station events; second route progress %.2f m, on track %d, stamp %llu\n", static_cast<double>(first.progress), events.size(),
                    static_cast<double>(second.progress), second.on_track ? 1 : 0, static_cast<unsigned long long>(second.progress_stamp));
        JAGE_CHECK(first.progress > 25 && events.size() == 2);
        JAGE_CHECK(second.progress == 0 && !second.on_track && second.progress_stamp == 0 && !second.progress_known);
        ar::release(rw.w);
    }
    (void)jage::platform::remove_file(ride);
    (void)jage::platform::remove_file(map);
}

// A game saved at 32 m after the station at 30 m fired and loaded into a new world where the phone still is: the station does not fire
// again; the one at 40 m fires once.
JAGE_TEST(track, a_saved_game_loaded_where_it_was_saved_never_fires_a_passed_station_again) {
    ar::link_ar_components();
    ar::RideOptions o;
    o.frames = 450;
    o.images = false;
    o.truth_detections = 16;
    o.markers = ar::route_markers(10, 20, 15);
    ar::RideOptions on = o;
    on.frames = 150;
    on.travel = {0, 32, 5, 32 + 17.5f};
    const std::string ride = "track-save.jagear", resumed = "track-save-2.jagear", map = "track-save.json";
    JAGE_CHECK(ar::write_recording(ride, ar::synthesize_ride(o)) == ar::Status::Ok);
    JAGE_CHECK(ar::write_recording(resumed, ar::synthesize_ride(on)) == ar::Status::Ok);
    JAGE_CHECK(jage::platform::write_text(map, ar::marker_list_json(o.markers)));
    std::vector<std::uint8_t> bytes;
    std::string error;
    std::size_t before = 0;
    {
        RouteWorld rw;
        populate(rw, ride, map, o.height, {station(30, 1), station(40, 1)}, true);
        const auto events = step(rw, [&] { return rw.w.get_read<ar::ArRoute>(rw.route)->progress >= 32; });
        for (const auto& [k, e] : events) before += k == 0 && e.kind == ar::StationEventKind::Entered ? 1 : 0;
        JAGE_CHECK(jage::sim::capture(rw.sim, nullptr, bytes, error));
        ar::release(rw.w);
    }
    std::size_t again = 0, next = 0;
    double progress = 0;
    {
        const std::shared_ptr<const jage::ecs::Snapshot> snap = jage::ecs::Snapshot::open(bytes, error);
        JAGE_CHECK(snap != nullptr);
        RouteWorld rw;
        if (snap != nullptr && jage::sim::restore(snap, rw.sim, nullptr, error)) {
            auto all = [&](jage::ecs::TypeId type) {
                std::vector<jage::ecs::Entity> out;
                jage::ecs::Query q(rw.w, jage::ecs::QueryDesc{{type}, {}, {}, {}, true});
                for (jage::ecs::ChunkView& v : q.chunks())
                    for (std::uint32_t r = 0; r < v.count; ++r) out.push_back(v.entities()[r]);
                return out;
            };
            for (const jage::ecs::Entity e : all(jage::ecs::type_id<ar::ArSession>())) rw.w.get<ar::ArSession>(e)->recording = jage::schema::intern(resumed);
            rw.route = all(jage::ecs::type_id<ar::ArRoute>()).front();
            rw.stations = all(jage::ecs::type_id<ar::RouteStation>());
            std::sort(rw.stations.begin(), rw.stations.end(), [](jage::ecs::Entity a, jage::ecs::Entity b) { return a.id() < b.id(); });
            for (const auto& [k, e] : step(rw, [] { return false; })) {
                again += k == 0 && e.kind != ar::StationEventKind::Left ? 1 : 0;
                next += k == 1 && e.kind == ar::StationEventKind::Entered ? 1 : 0;
            }
            progress = static_cast<double>(rw.w.get_read<ar::ArRoute>(rw.route)->progress);
        } else {
            std::printf("    restore: %s\n", error.c_str());
        }
        ar::release(rw.w);
    }
    std::printf("track: saved at 32 m after the 30 m station fired %zu times; loaded there: it fired %zu times more, the 40 m station %zu times, progress %.2f m\n", before, again, next, progress);
    JAGE_CHECK(before == 1 && again == 0 && next == 1 && progress > 41);
    for (const std::string& f : {ride, resumed, map}) (void)jage::platform::remove_file(f);
}
