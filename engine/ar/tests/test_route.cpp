// jage::ar marker map and localisation: the 4-DoF solve, the ambiguity rule, anchors, hiding and the ArRoute entity (manual 40).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/ar/recording.hpp"
#include "jage/ar/ride.hpp"
#include "jage/ar/route.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace ar = jage::ar;

namespace {

constexpr double kPi = 3.14159265358979323846;

ar::Quat yaw_quat(double degrees) {
    double s = 0, c = 0;
    jage::core::detmath::sincos(degrees * kPi / 360, s, c);
    return {0, static_cast<float>(s), 0, static_cast<float>(c)};
}

// The default stations and their animals 3 m behind each pair, away from the track.
std::vector<ar::Vec3> stations(const std::vector<ar::MarkerPlacement>& markers) {
    std::vector<ar::Vec3> out;
    for (const ar::MarkerPlacement& m : markers) out.push_back(m.pose.position);
    for (std::size_t i = 0; i + 1 < markers.size(); i += 2) {
        const ar::Vec3 a = markers[i].pose.position, b = markers[i + 1].pose.position;
        out.push_back({(a.x + b.x) / 2 + 3, (a.y + b.y) / 2, (a.z + b.z) / 2});
    }
    return out;
}

ar::MarkerMap map_of(const std::vector<ar::MarkerPlacement>& markers) {
    ar::MarkerMap map;
    std::string error;
    (void)ar::parse_marker_map(ar::marker_list_json(markers), map, error);
    return map;
}

struct Ride {
    ar::RideOptions options;
    std::shared_ptr<const ar::Recording> recording;
    ar::RideTruth truth;
};

Ride make_ride(const ar::RideOptions& o) {
    Ride r;
    r.options = o;
    r.recording = std::make_shared<const ar::Recording>(ar::synthesize_ride(o));
    std::string error;
    JAGE_CHECK(ar::parse_ride_truth(ar::ride_truth_json(o, *r.recording), r.truth, error) == ar::Status::Ok);
    return r;
}

// 1280 x 720, no images, truth detections from 16 px with corner noise.
ar::RideOptions base_ride(std::uint32_t frames) {
    ar::RideOptions o;
    o.frames = frames;
    o.images = false;
    o.truth_detections = 16;
    o.markers = ar::default_ride_markers();
    o.world.detection_noise_px = 0.3f;
    o.world.pose_noise_m = 0.0005f;
    o.world.pose_noise_deg = 0.02f;
    return o;
}

ar::RouteReplay replay(const Ride& ride, const ar::RouteOptions& route = {}) {
    ar::RouteReplayOptions o;
    o.data = ride.recording;
    o.map = map_of(ride.options.markers);
    o.route = route;
    ar::RouteReplay r;
    std::string error;
    JAGE_CHECK(ar::replay_route(o, r, error) == ar::Status::Ok);
    return r;
}

double yaw_error(double a, double b) {
    double d = a - b;
    while (d > 180) d -= 360;
    while (d <= -180) d += 360;
    return std::fabs(d);
}

}  // namespace

// Acceptance: drift, a known jump in a loss and an unseen jump; stations within 10 m at the measured frames, unfiltered.
JAGE_TEST(route, a_ride_with_drift_jumps_and_a_loss_keeps_the_stations_within_3_cm_in_the_median_after_relocalisation) {
    ar::RideOptions o = base_ride(600);
    o.world.drift = {0.02f, 0, 0.01f};
    o.world.drift_yaw = 0.05f;
    o.world.lost = {{8.0f, 9.0f}};
    o.world.jumps = {{8.5f, {0.3f, 0, -0.2f}, 2.0f, true}, {12.0f, {0.2f, 0.05f, -0.1f}, 1.0f, false}};
    const Ride ride = make_ride(o);
    ar::RouteOptions unfiltered;
    unfiltered.filter = false;
    const ar::RouteReplay r = replay(ride, unfiltered);
    std::map<std::uint64_t, std::uint32_t> measured;
    for (const ar::RouteFrame& f : r.frames) measured[f.index] = f.measured;
    std::vector<ar::Vec3> markers;
    for (const ar::MarkerPlacement& m : o.markers) markers.push_back(m.pose.position);
    const std::vector<ar::Vec3> all = stations(o.markers);
    const std::vector<ar::Vec3> behind(all.begin() + static_cast<std::ptrdiff_t>(o.markers.size()), all.end());
    // the unseen jump at 12 s (frame 361) moves everything until the next measurement re-places it
    std::uint64_t first_after = 0;
    for (const ar::RouteFrame& f : r.frames)
        if (f.index > 361 && f.measured > 0 && first_after == 0) first_after = f.index;
    double before_unseen = 0;
    std::vector<double> at;
    for (const ar::PlacementError& p : ar::placement_errors(r, ride.truth, markers, 10)) {
        if (measured[p.frame] > 0) at.push_back(p.metres * 100);
        if (p.frame > 361 && p.frame < first_after) before_unseen = std::max(before_unseen, p.metres);
    }
    std::sort(at.begin(), at.end());
    const double median = at.empty() ? 1e9 : at[at.size() / 2], p95 = at.empty() ? 1e9 : at[at.size() * 95 / 100], worst = at.empty() ? 1e9 : at.back();
    std::vector<double> far;
    for (const ar::PlacementError& p : ar::placement_errors(r, ride.truth, behind, 10))
        if (measured[p.frame] > 0) far.push_back(p.metres * 100);
    std::sort(far.begin(), far.end());
    std::printf("route: %llu measurements, %llu rejected, %llu acquisitions, %u anchors; stations at %zu measured frames median %.2f p95 %.2f max %.2f cm; 3 m behind a pair median %.1f p95 %.1f cm; "
                "before the re-placement after the unseen jump %.1f cm; solve %.1f us mean, %.1f us max\n",
                static_cast<unsigned long long>(r.stats.measurements), static_cast<unsigned long long>(r.stats.rejected), static_cast<unsigned long long>(r.stats.acquisitions),
                r.stats.anchors, at.size(), median, p95, worst, far.empty() ? 0 : far[far.size() / 2], far.empty() ? 0 : far[far.size() * 95 / 100],
                before_unseen * 100, static_cast<double>(r.stats.solve_ns) / static_cast<double>(std::max<std::uint64_t>(1, r.stats.solves)) / 1e3,
                static_cast<double>(r.stats.solve_max_ns) / 1e3);
    JAGE_CHECK(at.size() > 60 && median <= 3 && p95 <= 8 && worst <= 15);
    JAGE_CHECK(first_after != 0 && before_unseen > 0.1);
    JAGE_CHECK(r.stats.anchors == 6);
}

// Acceptance (section 3 (b)): a far marker seen nearly from the front has two yaw branches of nearly equal error. Taking
// the lower error each frame, as the earlier app did, flips between them; the localiser never commits the wrong one.
JAGE_TEST(route, the_ambiguity_rule_never_flips_a_far_near_frontal_marker) {
    ar::RideOptions o = base_ride(150);
    o.yaw = 0;
    o.truth_detections = 8;
    o.world.detection_noise_px = 0.5f;
    // a pair 1 m apart turned 12 degrees towards the track, 22 m ahead: about 7 to 40 px at 1280 x 720
    o.markers = {{7, 0.15f, {{0.3f, 1.2f, -22.0f}, yaw_quat(-12)}}, {8, 0.15f, {{1.28f, 1.2f, -22.2f}, yaw_quat(-12)}}};
    const Ride ride = make_ride(o);
    const double truth_yaw = 0;  // the ride's world has no drift: the alignment is the identity
    std::uint64_t frames = 0, flips = 0;
    for (const ar::RecordedFrame& rf : ride.recording->frames)
        for (const ar::Detection& d : rf.detections) {
            ar::Sighting s;
            s.marker = *map_of(o.markers).find(d.id);
            for (int i = 0; i < 4; ++i) s.corners[i] = d.corners[i];
            s.sensor = rf.frame.sensor.physical;
            s.intrinsics = rf.frame.intrinsics;
            ar::AlignmentFit b[2];
            if (ar::alignment_branches({&s, 1}, b) == 0) continue;
            ++frames;
            flips += yaw_error(b[0].alignment.yaw * 180 / kPi, truth_yaw) > 8 ? 1u : 0u;
        }
    const ar::RouteReplay r = replay(ride);
    std::uint64_t accepted = 0, wrong = 0;
    double worst = 0;
    for (const ar::RouteMeasurement& m : r.measurements) {
        if (!m.accepted) continue;
        ++accepted;
        const double err = yaw_error(m.alignment.yaw * 180 / kPi, truth_yaw);
        worst = std::max(worst, err);
        wrong += err > 8 ? 1u : 0u;
    }
    std::printf("route: lower error per frame flips in %llu of %llu frames; the localiser waited %llu frames, accepted %llu, wrong branch %llu, yaw error at most %.2f deg\n",
                static_cast<unsigned long long>(flips), static_cast<unsigned long long>(frames), static_cast<unsigned long long>(r.stats.ambiguous),
                static_cast<unsigned long long>(accepted), static_cast<unsigned long long>(wrong), worst);
    JAGE_CHECK(frames > 50 && flips > 100);
    JAGE_CHECK(accepted > 20 && wrong == 0);
    // without the yaw prior a weak frame of the pair slides to the other branch once localised
    ar::RouteOptions no_prior;
    no_prior.prior_yaw_deg = 0;
    std::uint64_t wrong_without = 0;
    for (const auto route_replay = replay(ride, no_prior); const ar::RouteMeasurement& m : route_replay.measurements)
        if (m.accepted) wrong_without += yaw_error(m.alignment.yaw * 180 / kPi, truth_yaw) > 8 ? 1u : 0u;
    std::printf("route: without the yaw prior %llu measurements on the wrong branch\n", static_cast<unsigned long long>(wrong_without));
    JAGE_CHECK(wrong_without > 0);
}

// Acceptance: an alignment far from the identity (ARCore's world starts wherever the phone did) localises as well.
JAGE_TEST(route, an_alignment_far_from_the_identity_localises_as_well) {
    ar::RideOptions o = base_ride(300);
    o.world.jumps = {{0.0f, {20.0f, 0.5f, -15.0f}, 137.0f, false}};
    const Ride ride = make_ride(o);
    ar::RouteOptions unfiltered;
    unfiltered.filter = false;
    const ar::RouteReplay r = replay(ride, unfiltered);
    std::vector<ar::Vec3> markers;
    for (const ar::MarkerPlacement& m : o.markers) markers.push_back(m.pose.position);
    std::map<std::uint64_t, std::uint32_t> measured;
    for (const ar::RouteFrame& f : r.frames) measured[f.index] = f.measured;
    std::vector<double> at;
    for (const ar::PlacementError& p : ar::placement_errors(r, ride.truth, markers, 10))
        if (measured[p.frame] > 0) at.push_back(p.metres * 100);
    std::sort(at.begin(), at.end());
    const double median = at.empty() ? 1e9 : at[at.size() / 2], worst = at.empty() ? 1e9 : at.back();
    std::printf("route: 137 degrees and 25 m from the identity, %zu measured frames, stations median %.2f max %.2f cm\n", at.size(), median, worst);
    JAGE_CHECK(at.size() > 30 && median <= 3 && worst <= 15);
}

// Once localised, measurements that keep failing (here a marker moved 1.5 m from its place in the map) send the route back to searching, hidden.
JAGE_TEST(route, a_route_whose_measurements_keep_failing_searches_again_and_hides) {
    const Ride ride = make_ride(base_ride(600));
    ar::RouteReplayOptions o;
    o.data = ride.recording;
    o.map = map_of(ride.options.markers);
    for (ar::MapMarker& m : o.map.markers)
        if (m.id == 3) m.pose.position.x += 1.5f;
    auto run = [&](std::uint32_t search_after, std::uint64_t& hidden_tracking) {
        o.route.search_after = search_after;
        ar::RouteReplay r;
        std::string error;
        JAGE_CHECK(ar::replay_route(o, r, error) == ar::Status::Ok);
        hidden_tracking = 0;
        bool localised = false;
        for (const ar::RouteFrame& f : r.frames) {
            localised = localised || f.localised;
            hidden_tracking += localised && f.tracking && !f.visible ? 1u : 0u;
        }
        return r.stats;
    };
    std::uint64_t hidden = 0, hidden_never = 0;
    const ar::RouteStats with = run(15, hidden), never = run(1000000, hidden_never);
    std::printf("route: a marker 1.5 m off its map place: %llu rejected, %llu searches, %llu tracking frames hidden after the first localisation; never searching: %llu rejected, %llu hidden\n",
                static_cast<unsigned long long>(with.rejected), static_cast<unsigned long long>(with.searches), static_cast<unsigned long long>(hidden),
                static_cast<unsigned long long>(never.rejected), static_cast<unsigned long long>(hidden_never));
    JAGE_CHECK(with.searches > 0 && hidden > 0 && never.searches == 0 && hidden_never == 0);
}

// Acceptance: the oblique far markers of the default stations take the correct branch in every accepted measurement.
JAGE_TEST(route, oblique_far_markers_take_the_correct_branch_every_time) {
    ar::RideOptions o = base_ride(600);
    o.world.detection_noise_px = 0.5f;
    const Ride ride = make_ride(o);
    const ar::RouteReplay r = replay(ride);
    std::uint64_t accepted = 0, wrong = 0;
    for (const ar::RouteMeasurement& m : r.measurements) {
        if (!m.accepted) continue;
        ++accepted;
        wrong += yaw_error(m.alignment.yaw * 180 / kPi, 0) > 8 ? 1u : 0u;
    }
    std::printf("route: oblique far markers, %llu accepted, %llu on the wrong branch\n", static_cast<unsigned long long>(accepted), static_cast<unsigned long long>(wrong));
    JAGE_CHECK(accepted > 100 && wrong == 0);
}

// Acceptance: content is hidden in every frame the camera does not track and comes back after a loss in which ARCore
// corrected its world without a jump against the picture, because the anchors moved with it; without anchors it jumps.
JAGE_TEST(route, content_is_hidden_while_not_tracking_and_returns_without_a_jump) {
    ar::RideOptions o = base_ride(150);
    // two markers on the left seen early, the content on the right still in view when tracking returns and the markers are behind
    o.markers = {{1, 0.3f, {{-2.0f, 1.2f, -12.0f}, yaw_quat(30)}}, {2, 0.3f, {{-2.4f, 1.2f, -12.3f}, yaw_quat(30)}}};
    o.world.lost = {{2.0f, 2.5f}};
    o.world.jumps = {{2.2f, {0.4f, 0, 0.3f}, 3.0f, true}};
    const Ride ride = make_ride(o);
    const ar::Vec3 content{3.0f, 1.0f, -16.0f};
    // the placement error as a vector before the loss and after it; the anchors carry ARCore's jump, so after is before turned by the jump
    auto jump = [&](const ar::RouteReplay& r, std::uint32_t& measured) {
        measured = 0;
        ar::Vec3 before{}, after{};
        bool have_before = false, have_after = false;
        for (const ar::RouteFrame& f : r.frames) {
            const ar::Pose* e = ride.truth.at(f.timestamp_ns);
            if (e == nullptr || !f.visible) continue;
            const ar::Vec3 shown = ar::apply(f.alignment, content), truth = ar::apply(*e, content);
            const ar::Vec3 d{shown.x - truth.x, shown.y - truth.y, shown.z - truth.z};
            if (f.index <= 60) before = d, have_before = true;
            if (f.index > 75 && !have_after) after = d, have_after = true;
            if (f.index > 75) measured += f.measured;
        }
        if (!have_before || !have_after) return 1e9;
        const ar::Vec3 turned = ar::rotate(yaw_quat(3.0), before);
        return std::sqrt(static_cast<double>((after.x - turned.x) * (after.x - turned.x) + (after.y - turned.y) * (after.y - turned.y) + (after.z - turned.z) * (after.z - turned.z)));
    };
    const ar::RouteReplay r = replay(ride);
    std::uint64_t untracked = 0, shown_untracked = 0;
    for (const ar::RouteFrame& f : r.frames) untracked += f.tracking ? 0u : 1u, shown_untracked += f.visible && !f.tracking ? 1u : 0u;
    ar::RouteOptions no_anchors;
    no_anchors.anchors = false;
    std::uint32_t after = 0, after_without = 0;
    const double with = jump(r, after), without = jump(replay(ride, no_anchors), after_without);
    std::printf("route: %llu untracked frames, %llu shown; content jumps %.2f cm against the picture when tracking returns with anchors, %.1f cm without; measurements after the loss %u\n",
                static_cast<unsigned long long>(untracked), static_cast<unsigned long long>(shown_untracked), with * 100, without * 100, after);
    JAGE_CHECK(untracked >= 14 && shown_untracked == 0 && r.stats.measurements > 5 && after == 0);
    JAGE_CHECK(with <= 0.01 && without > 0.3);
}

// The map file: a ride's marker list reads as a map with default uncertainties, the map writes and reads back, duplicates and bad rotations
// are refused with a reason.
JAGE_TEST(route, a_marker_map_reads_a_ride_list_and_refuses_duplicates_and_bad_rotations) {
    ar::MarkerMap map;
    std::string error;
    JAGE_CHECK(ar::parse_marker_map(ar::marker_list_json(ar::default_ride_markers()), map, error) == ar::Status::Ok && map.markers.size() == 6);
    JAGE_CHECK(map.find(3) != nullptr && map.find(3)->sigma_position == 0.02f && map.find(9) == nullptr);
    map.markers[1].sigma_yaw = 0.5f;
    ar::MarkerMap back;
    JAGE_CHECK(ar::parse_marker_map(ar::marker_map_json(map), back, error) == ar::Status::Ok && back.markers.size() == 6 && back.markers[1].sigma_yaw == 0.5f &&
               back.markers[4].pose == map.markers[4].pose);
    std::vector<ar::MarkerPlacement> twice = ar::default_ride_markers();
    twice[1].id = twice[0].id;
    JAGE_CHECK(ar::parse_marker_map(ar::marker_list_json(twice), back, error) == ar::Status::Corrupt && error.find("twice") != std::string::npos);
    std::vector<ar::MarkerPlacement> bad = ar::default_ride_markers();
    bad[2].pose.rotation = {0, 0, 0, 2};
    JAGE_CHECK(ar::parse_marker_map(ar::marker_list_json(bad), back, error) == ar::Status::Corrupt && error.find("unit quaternion") != std::string::npos);
}

// The fuzz night's input: a rotation whose norm is 0.99915 (its squared length 0.99831) is a unit rotation, and the map takes it.
JAGE_TEST(route, a_rotation_whose_norm_is_within_a_thousandth_of_one_is_a_unit_rotation) {
    ar::MarkerMap map;
    std::string error;
    JAGE_CHECK(ar::parse_marker_map(R"({"markers":[{"id":0,"size":8,"position":[2,5,1],"rotation":[0,0.259,0,0.965]}]})", map, error) == ar::Status::Ok);
    JAGE_CHECK(map.markers.size() == 1 && ar::unit_rotation(map.markers[0].pose.rotation));
    JAGE_CHECK(!ar::unit_rotation(ar::Quat{0, 0.259f, 0, 0.964f}));
}

// The replay's placements hash the same on every machine (the solve and the ride are double arithmetic without contraction and the
// engine's own sine and cosine): the pinned value is Apple clang's on arm64.
JAGE_TEST(route, the_route_replay_is_the_same_on_every_machine) {
    ar::RideOptions o = base_ride(240);
    o.world.drift = {0.02f, 0, 0.01f};
    o.world.jumps = {{4.0f, {0.2f, 0, 0}, 1.0f, false}};
    const ar::RouteReplay a = replay(make_ride(o)), b = replay(make_ride(o));
    std::printf("route: replay hash %016llx\n", static_cast<unsigned long long>(a.hash));
    std::printf("route: replay hash again %016llx, %llu measurements\n", static_cast<unsigned long long>(b.hash), static_cast<unsigned long long>(a.stats.measurements));
    JAGE_CHECK(a.hash == b.hash && a.stats.measurements > 30);
    JAGE_CHECK(a.hash == 0xa203f08788fbe818ull);
}

// The ECS side: the ArRoute entity's Transform is the localiser's alignment, its children are hidden until it is localised and while the
// camera does not track, an author-disabled child stays disabled, and a world without a route pays an empty query.
JAGE_TEST(route, an_ar_route_entity_places_and_hides_its_children_and_a_world_without_one_pays_an_empty_query) {
    ar::link_ar_components();
    ar::RideOptions o = base_ride(240);
    o.world.lost = {{5.0f, 5.5f}};
    o.world.drift = {0.02f, 0, 0};
    const std::string ride = "route-ecs-ride.jagear", map = "route-ecs-map.json";
    JAGE_CHECK(ar::write_recording(ride, ar::synthesize_ride(o)) == ar::Status::Ok);
    JAGE_CHECK(jage::platform::write_text(map, ar::marker_list_json(o.markers)));
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity e = w.create<ar::ArSession>();
    w.get<ar::ArSession>(e)->backend = ar::BackendKind::Null;
    w.get<ar::ArSession>(e)->recording = jage::schema::intern(ride);
    const jage::ecs::Entity t = w.create<ar::ArMarkerTracker>();
    w.get<ar::ArMarkerTracker>(t)->detector = jage::schema::intern("recorded");
    sim.run(2);
    jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<ar::ArRoute>()}, {}, {}, {}, false});
    std::uint32_t found = 0;
    const std::int64_t t0 = jage::platform::monotonic_ns();
    for (int i = 0; i < 100000; ++i)
        for (jage::ecs::ChunkView& v : q.chunks()) found += v.count;
    const double per = static_cast<double>(jage::platform::monotonic_ns() - t0) / 100000.0;
    JAGE_CHECK(found == 0 && ar::route_of(w) == nullptr);
    const jage::ecs::Entity route = w.create<ar::ArRoute, jage::scene::Transform>();
    w.get<ar::ArRoute>(route)->map = jage::schema::intern(map);
    const jage::ecs::Entity animal = w.create<jage::scene::Transform>(), off = w.create<jage::scene::Transform>();
    JAGE_CHECK(jage::ecs::set_parent(w, animal, route) && jage::ecs::set_parent(w, off, route));
    w.set_enabled(off, false);
    std::uint64_t steps = 0, shown = 0, hidden_untracked = 0, untracked = 0, placed = 0, before = 0;
    bool localised = false;
    while (ar::session_of(w) != nullptr && ar::session_of(w)->state() == ar::SessionState::Running && steps < 2000) {
        sim.run(1);
        ++steps;
        const ar::ArRoute& c = *w.get_read<ar::ArRoute>(route);
        const bool tracking = ar::session_of(w)->frame().tracking == ar::TrackingState::Tracking;
        localised = localised || c.state == ar::RouteState::Localised;
        if (!localised) before += w.enabled(animal) ? 1u : 0u;
        if (c.visible) ++shown;
        if (!tracking) ++untracked, hidden_untracked += w.enabled(animal) ? 0u : 1u;
        JAGE_CHECK(w.enabled(animal) == c.visible && !w.enabled(off));
        const ar::RouteLocaliser* l = ar::route_of(w);
        if (l != nullptr && c.state == ar::RouteState::Localised) {
            const jage::scene::Transform& tr = *w.get_read<jage::scene::Transform>(route);
            placed += tr.position.x == l->pose().position.x && tr.position.z == l->pose().position.z && tr.rotation.y == l->pose().rotation.y && tr.rotation.w == l->pose().rotation.w ? 1u : 0u;
        }
    }
    const ar::ArRoute& c = *w.get_read<ar::ArRoute>(route);
    std::printf("route: without a route the empty query costs %.1f ns per step; %llu steps, %llu shown, %llu untracked all hidden %llu, %llu measurements, %u anchors\n", per,
                static_cast<unsigned long long>(steps), static_cast<unsigned long long>(shown), static_cast<unsigned long long>(untracked),
                static_cast<unsigned long long>(hidden_untracked), static_cast<unsigned long long>(c.measurements), c.anchors);
    JAGE_CHECK(localised && before == 0 && shown > 100 && untracked > 20 && hidden_untracked == untracked && placed > 100 && c.anchors > 0 && c.residual_px > 0);
    w.destroy(route);
    sim.run(1);
    JAGE_CHECK(ar::route_of(w) == nullptr && w.enabled(animal) && !w.enabled(off));
    ar::release(w);
    (void)jage::platform::remove_file(ride);
    (void)jage::platform::remove_file(map);
}



// Acceptance: an unseen 0.5 m offset of ARCore's world is re-placed within two detections.
JAGE_TEST(route, an_injected_half_metre_offset_is_re_placed_within_two_detections) {
    ar::RideOptions o = base_ride(450);
    o.world.jumps = {{7.0f, {0.5f, 0, 0}, 0, false}};
    const Ride ride = make_ride(o);
    std::vector<ar::Vec3> markers;
    for (const ar::MarkerPlacement& mk : o.markers) markers.push_back(mk.pose.position);
    // the re-placements, and the stations' error at the first frame shown after the snap
    auto check = [&](const ar::RouteReplay& r, const char* name) {
        const ar::RouteMetrics m = ar::route_metrics(r, map_of(o.markers), &ride.truth, {});
        std::uint32_t worst = 0;
        double ms = 0, after = -1;
        for (std::size_t i = 0; i < m.replacement_detections.size(); ++i) worst = std::max(worst, m.replacement_detections[i]), ms = std::max(ms, m.replacement_ms[i]);
        std::int64_t snap = -1;
        for (const ar::RouteMeasurement& x : r.measurements)
            if (x.snapped && snap < 0) snap = x.delivered_ns;
        std::map<std::uint64_t, std::int64_t> when;
        for (const ar::RouteFrame& f : r.frames) when[f.index] = f.timestamp_ns;
        for (const ar::PlacementError& p : ar::placement_errors(r, ride.truth, markers, 10))
            if (after < 0 && snap >= 0 && when[p.frame] > snap) after = p.metres * 100;
        std::printf("route: %s: a 0.5 m offset re-placed %zu times, within %u detections and %.1f ms at most; stations %.2f cm off after the snap\n", name,
                    m.replacement_detections.size(), worst, ms, after);
        return !m.replacement_detections.empty() && worst <= 2 && after >= 0 && after < 5;
    };
    JAGE_CHECK(check(replay(ride), "every frame detected"));
    // detections at 3 Hz: the second disagreement comes after the 200 ms window and snaps because it agrees with the first
    auto sparse = std::make_shared<ar::Recording>(*ride.recording);
    for (std::size_t i = 0; i < sparse->frames.size(); ++i)
        if (i % 10 != 0) sparse->frames[i].detections.clear();
    ar::RouteReplayOptions ro;
    ro.data = sparse;
    ro.map = map_of(o.markers);
    ar::RouteReplay r;
    std::string error;
    JAGE_CHECK(ar::replay_route(ro, r, error) == ar::Status::Ok);
    JAGE_CHECK(check(r, "3 Hz detections"));
}

// Acceptance: under the default shake with drift the filter lowers the jitter p95 against the unfiltered alignment; its lag is stated.
JAGE_TEST(route, the_filter_lowers_the_jitter_under_shake_at_a_stated_lag) {
    ar::RideOptions o = base_ride(600);
    o.world.drift = {0.02f, 0, 0.01f};
    o.world.drift_yaw = 0.05f;
    const Ride ride = make_ride(o);
    ar::RouteOptions off;
    off.filter = false;
    const ar::RouteReplay f = replay(ride), u = replay(ride, off);
    const ar::RouteMetrics mf = ar::route_metrics(f, map_of(o.markers), &ride.truth, {}), mu = ar::route_metrics(u, map_of(o.markers), &ride.truth, {});
    auto at_measured = [&](const ar::RouteReplay& r) {
        std::map<std::uint64_t, std::uint32_t> measured;
        for (const ar::RouteFrame& fr : r.frames) measured[fr.index] = fr.measured;
        std::vector<double> v;
        std::vector<ar::Vec3> markers;
        for (const ar::MarkerPlacement& mk : o.markers) markers.push_back(mk.pose.position);
        for (const ar::PlacementError& p : ar::placement_errors(r, ride.truth, markers, 10))
            if (measured[p.frame] > 0) v.push_back(p.metres * 100);
        return ar::quantiles(v);
    };
    const ar::Quantiles ef = at_measured(f), eu = at_measured(u);
    // the lag a ramp would see at the cutoffs the filter ran at, 1 / (2 pi f_c): computed, not measured
    const double lag = f.stats.lag_sum_ms / static_cast<double>(std::max<std::uint64_t>(1, f.stats.blends)),
                 yaw_lag = f.stats.yaw_lag_sum_ms / static_cast<double>(std::max<std::uint64_t>(1, f.stats.blends));
    std::printf("route: jitter p50 %.2f p95 %.2f px filtered, %.2f %.2f unfiltered; lag %.0f ms shift, %.0f ms yaw; stations at measured frames p50 %.2f p95 %.2f max %.2f cm filtered, "
                "%.2f %.2f %.2f unfiltered; filter %.2f us mean\n",
                mf.jitter_px.p50, mf.jitter_px.p95, mu.jitter_px.p50, mu.jitter_px.p95, lag, yaw_lag, ef.p50, ef.p95, ef.max, eu.p50, eu.p95, eu.max,
                static_cast<double>(f.stats.filter_ns) / static_cast<double>(std::max<std::uint64_t>(1, f.stats.filters)) / 1e3);
    JAGE_CHECK(mf.jitter_px.n > 100 && mf.jitter_px.p95 < mu.jitter_px.p95);
    JAGE_CHECK(ef.p50 <= 1.5 && ef.p95 <= 4.5 && ef.max <= 25 && ef.p95 < eu.p95);
}

// The drift between stations against an injected 2 cm/s at 3.5 m/s (0.57 cm per m), unfiltered.
JAGE_TEST(route, metrics_measure_the_drift_between_stations) {
    ar::RideOptions o = base_ride(600);
    o.world.drift = {0.02f, 0, 0};
    const Ride ride = make_ride(o);
    ar::RouteOptions off;
    off.filter = false;
    const ar::RouteMetrics m = ar::route_metrics(replay(ride, off), map_of(o.markers), &ride.truth, {});
    std::printf("route: drift between stations %llu samples, median %.2f cm per m (injected 0.57)\n", static_cast<unsigned long long>(m.drift_cm_per_m.n), m.drift_cm_per_m.p50);
    JAGE_CHECK(m.drift_cm_per_m.n >= 2 && m.drift_cm_per_m.p50 > 0.3 && m.drift_cm_per_m.p50 < 0.9);
}

// jage ar metrics over a recording without truth: each detection against the alignment shown the frame before is the reference.
JAGE_TEST(route, metrics_read_a_recording_without_truth) {
    const Ride ride = make_ride(base_ride(300));
    const ar::RouteMetrics m = ar::route_metrics(replay(ride), map_of(ride.options.markers), nullptr, {});
    std::uint64_t chunks = 0;
    for (const ar::ResidualBand& b : m.bands) chunks += b.chunks;
    std::printf("route: without truth %llu corner residuals p50 %.2f px, jitter p95 %.2f px, time to content %.0f ms, %zu bands\n", static_cast<unsigned long long>(m.corner_residual_px.n),
                m.corner_residual_px.p50, m.jitter_px.p95, m.time_to_content_ms, m.bands.size());
    JAGE_CHECK(m.corner_residual_px.n > 50 && m.jitter_px.n > 50 && m.time_to_content_ms >= 0 && m.bands.size() == 4 && chunks > 0 && m.station_error_cm.n == 0);
}

namespace {

const std::int64_t kStart = 1000000000;
std::int64_t at_s(double s) { return kStart + static_cast<std::int64_t>(s * 1e9); }

ar::RouteReplay replay_of(std::shared_ptr<const ar::Recording> data, const std::vector<ar::MarkerPlacement>& markers, const ar::RouteOptions& route = {}, std::uint32_t laps = 1,
                          std::uint32_t delay_steps = 0) {
    ar::RouteReplayOptions o;
    o.data = std::move(data);
    o.map = map_of(markers);
    o.route = route;
    o.laps = laps;
    o.delay_steps = delay_steps;
    ar::RouteReplay r;
    std::string error;
    JAGE_CHECK(ar::replay_route(o, r, error) == ar::Status::Ok);
    return r;
}

std::shared_ptr<ar::Recording> without_detections(const Ride& ride, double from_s, double to_s = 1e9) {
    auto rec = std::make_shared<ar::Recording>(*ride.recording);
    for (ar::RecordedFrame& rf : rec->frames)
        if (rf.frame.timestamp_ns >= at_s(from_s) && rf.frame.timestamp_ns < at_s(to_s)) rf.detections.clear();
    return rec;
}

double distance(ar::Vec3 a, ar::Vec3 b) {
    const double dx = static_cast<double>(a.x) - static_cast<double>(b.x), dy = static_cast<double>(a.y) - static_cast<double>(b.y), dz = static_cast<double>(a.z) - static_cast<double>(b.z);
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// Two prints 0.3 m wide turned 30 degrees, about d metres from the route origin; the ride starts 12 m before them.
ar::RideOptions station_ride(float d, std::uint32_t frames) {
    ar::RideOptions o = base_ride(frames);
    o.markers = {{1, 0.3f, {{-2.0f, 1.2f, -d}, yaw_quat(30)}}, {2, 0.3f, {{-2.4f, 1.2f, -d - 0.3f}, yaw_quat(30)}}};
    o.travel = {0, d - 12, 5, d - 12 + 17.5f};
    return o;
}

}  // namespace

// ARCore refines gravity: its world tilts 0.5 degrees about a station's marker. Content at that marker stays at its height, whatever the
// station's distance from the route origin.
JAGE_TEST(route, a_tilt_refinement_about_a_station_keeps_its_content_at_its_height) {
    double worst = 0;
    for (const float d : {5.0f, 50.0f, 150.0f}) {
        ar::RideOptions o = station_ride(d, 150);
        const ar::Vec3 at{-2.2f, 1.2f, -d - 0.15f};
        o.world.jumps = {{2.5f, {}, 0, true, 0.5f, at}};
        const Ride ride = make_ride(o);
        const ar::RouteReplay r = replay_of(without_detections(ride, 2.4), o.markers);
        double before = 0, jump = 0;
        bool have = false;
        std::uint64_t after = 0;
        for (const ar::RouteFrame& f : r.frames) {
            if (!f.visible) continue;
            const double y = static_cast<double>(ar::apply(f.alignment, at).y);
            // a frame's time is 1e9 + n * 33333333 ns and the jump comes at frame 75, whose time is just below 3.5e9
            if (f.timestamp_ns < at_s(2.45)) before = y, have = true;
            else if (have) jump = std::max(jump, std::fabs(y - before)), ++after;
        }
        std::printf("route: a 0.5 degree tilt about a station %.0f m from the origin moves its content %.2f cm up or down (%llu frames after)\n", static_cast<double>(d), jump * 100,
                    static_cast<unsigned long long>(after));
        JAGE_CHECK(have && after > 20);
        worst = std::max(worst, jump);
    }
    JAGE_CHECK(worst < 0.01);
}

// Tracking returns after a loss while ARCore has not found the held anchors again (a new map): the alignment is not known in the new
// world, so the content stays hidden until an anchor tracks again or a marker is measured.
JAGE_TEST(route, content_stays_hidden_after_a_loss_until_an_anchor_tracks_again) {
    ar::RideOptions o = base_ride(150);
    o.markers = {{1, 0.3f, {{-2.0f, 1.2f, -12.0f}, yaw_quat(30)}}, {2, 0.3f, {{-2.4f, 1.2f, -12.3f}, yaw_quat(30)}}};
    o.world.lost = {{2.0f, 2.5f, 3.5f}};
    o.world.jumps = {{2.2f, {0.4f, 0, 0.3f}, 3.0f, true}};
    const Ride ride = make_ride(o);
    const ar::RouteReplay r = replay(ride);
    const ar::Vec3 content{3.0f, 1.0f, -16.0f};
    std::uint64_t unanchored = 0, shown_unanchored = 0, shown_after = 0, measured_after = 0;
    double worst_after = 0;
    for (const ar::RouteFrame& f : r.frames) {
        if (f.timestamp_ns >= at_s(2.0)) measured_after += f.measured;
        if (f.tracking && f.timestamp_ns >= at_s(2.55) && f.timestamp_ns < at_s(3.45)) ++unanchored, shown_unanchored += f.visible ? 1u : 0u;
        if (f.visible && f.timestamp_ns >= at_s(3.6)) {
            ++shown_after;
            worst_after = std::max(worst_after, distance(ar::apply(f.alignment, content), ar::apply(*ride.truth.at(f.timestamp_ns), content)));
        }
    }
    std::printf("route: %llu tracking frames without a tracking anchor after the loss, %llu shown; %llu shown once the anchors track, content within %.2f cm; %llu measurements after the loss\n",
                static_cast<unsigned long long>(unanchored), static_cast<unsigned long long>(shown_unanchored), static_cast<unsigned long long>(shown_after), worst_after * 100,
                static_cast<unsigned long long>(measured_after));
    JAGE_CHECK(unanchored > 20 && measured_after == 0 && shown_unanchored == 0);
    JAGE_CHECK(shown_after > 20 && worst_after < 0.1);
}

// One frame of a single print standing 1.5 m off its map place and turned, and a frame with an id seen twice, never move a localised route.
JAGE_TEST(route, one_frame_of_a_moved_or_doubled_marker_never_moves_the_localised_route) {
    const Ride ride = make_ride(base_ride(300));
    const std::vector<ar::MarkerPlacement>& markers = ride.options.markers;
    auto rec = std::make_shared<ar::Recording>(*ride.recording);
    auto bogus = [&](const ar::RecordedFrame& rf, float turn, ar::Detection& out) {
        for (const ar::Detection& d : rf.detections)
            for (const ar::MarkerPlacement& m : markers) {
                if (m.id != d.id) continue;
                ar::MarkerPlacement moved = m;
                moved.pose.position.x += 1.5f;
                moved.pose.rotation = ar::compose({{}, yaw_quat(static_cast<double>(turn))}, {{}, m.pose.rotation}).rotation;
                float edge = 0;
                out = d;
                if (ar::marker_in_frame(moved, rf.frame, out.corners, edge)) return true;
            }
        return false;
    };
    std::vector<std::size_t> single, doubled;
    std::size_t next = 0;
    for (const float turn : {20.0f, 40.0f, 60.0f}) {
        for (std::size_t k = next; k < rec->frames.size(); ++k) {
            ar::Detection d;
            if (rec->frames[k].frame.timestamp_ns < at_s(3.0) || !bogus(rec->frames[k], turn, d)) continue;
            rec->frames[k].detections = {d};
            single.push_back(k);
            next = k + 20;
            break;
        }
    }
    for (std::size_t k = next; k < rec->frames.size(); ++k) {
        ar::Detection d;
        if (rec->frames[k].detections.size() < 2 || !bogus(rec->frames[k], 0, d)) continue;
        rec->frames[k].detections.insert(rec->frames[k].detections.begin(), d);
        doubled.push_back(k);
        break;
    }
    JAGE_CHECK(single.size() == 3 && doubled.size() == 1);
    const ar::RouteReplay r = replay_of(rec, markers);
    std::map<std::int64_t, std::size_t> by_time;
    for (std::size_t i = 0; i < r.frames.size(); ++i) by_time[r.frames[i].timestamp_ns] = i;
    double worst = 0;
    std::uint32_t acquired = 0;
    for (const std::size_t k : single) {
        const std::size_t i = by_time[rec->frames[k].frame.timestamp_ns];
        JAGE_CHECK(i > 0 && r.frames[i].visible && r.frames[i - 1].visible);
        for (const ar::MarkerPlacement& m : markers) worst = std::max(worst, distance(ar::apply(r.frames[i].alignment, m.pose.position), ar::apply(r.frames[i - 1].alignment, m.pose.position)));
        for (const ar::RouteMeasurement& x : r.measurements) acquired += x.timestamp_ns == rec->frames[k].frame.timestamp_ns && x.accepted && x.acquired ? 1u : 0u;
    }
    const std::int64_t twice = rec->frames[doubled[0]].frame.timestamp_ns;
    std::uint32_t ids = 0, used = 0;
    bool accepted = false;
    for (const ar::Detection& d : rec->frames[doubled[0]].detections) ids += d.id != rec->frames[doubled[0]].detections[0].id ? 1u : 0u;
    for (const ar::RouteMeasurement& x : r.measurements)
        if (x.timestamp_ns == twice) used = x.markers, accepted = x.accepted && !x.held_back;
    std::printf("route: one frame of a moved print turned 20, 40 or 60 degrees moves the route %.2f cm at most (%u taken as a new acquisition); an id seen twice: %u markers measured of %u others, accepted %d\n",
                worst * 100, acquired, used, ids, accepted ? 1 : 0);
    JAGE_CHECK(worst < 0.03);
    JAGE_CHECK(accepted && used == ids);
}

// jage play --ar-replay loops a recording and its frame times start over each lap: every lap localises as well as the first.
JAGE_TEST(route, a_looped_replay_localises_every_lap_as_well_as_the_first) {
    ar::RideOptions o = base_ride(600);
    o.world.drift = {0.02f, 0, 0.01f};
    o.world.drift_yaw = 0.05f;
    o.world.lost = {{8.0f, 9.0f}};
    o.world.jumps = {{8.5f, {0.3f, 0, -0.2f}, 2.0f, true}, {12.0f, {0.2f, 0.05f, -0.1f}, 1.0f, false}};
    const Ride ride = make_ride(o);
    const ar::RouteReplay r = replay_of(ride.recording, o.markers, {}, 3);
    std::vector<ar::Vec3> markers;
    for (const ar::MarkerPlacement& m : o.markers) markers.push_back(m.pose.position);
    std::vector<std::uint32_t> lap_of(r.frames.size(), 0);
    for (std::size_t i = 1; i < r.frames.size(); ++i) lap_of[i] = lap_of[i - 1] + (r.frames[i].timestamp_ns < r.frames[i - 1].timestamp_ns ? 1u : 0u);
    std::map<std::uint64_t, std::size_t> at_index;
    for (std::size_t i = 0; i < r.frames.size(); ++i) at_index[r.frames[i].index] = i;
    std::vector<std::vector<double>> laps(3);
    for (const ar::PlacementError& p : ar::placement_errors(r, ride.truth, markers, 10))
        if (r.frames[at_index[p.frame]].measured > 0) laps[lap_of[at_index[p.frame]]].push_back(p.metres * 100);
    ar::Quantiles q[3];
    for (int i = 0; i < 3; ++i) q[i] = ar::quantiles(laps[static_cast<std::size_t>(i)]);
    std::printf("route: three laps of a looped replay, stations at measured frames p50 %.2f %.2f %.2f, p95 %.2f %.2f %.2f, max %.1f %.1f %.1f cm over %llu %llu %llu frames\n", q[0].p50, q[1].p50, q[2].p50, q[0].p95,
                q[1].p95, q[2].p95, q[0].max, q[1].max, q[2].max, static_cast<unsigned long long>(q[0].n), static_cast<unsigned long long>(q[1].n), static_cast<unsigned long long>(q[2].n));
    JAGE_CHECK(lap_of.back() == 2 && q[0].n > 60);
    for (int i = 1; i < 3; ++i) JAGE_CHECK(q[i].n + 10 >= q[0].n && q[i].p50 <= q[0].p50 + 0.5 && q[i].p95 <= q[0].p95 + 1);
}

namespace {

struct RampLag {
    double shift_ms = 0, yaw_ms = 0, shift_raw_ms = 0, yaw_raw_ms = 0;  // filtered and unfiltered, against the truth
};

// The steady lag on a ramp of ARCore's world against the truth, at the marker nearest the camera: 0.1 m/s along x, then 0.5 degrees per second.
RampLag ramp_lag(std::uint32_t fps) {
    RampLag out;
    for (int yaw_ramp = 0; yaw_ramp < 2; ++yaw_ramp)
        for (int filtered = 0; filtered < 2; ++filtered) {
            ar::RideOptions o = base_ride(20 * fps);
            o.fps = fps;
            // a camera standing before three markers, every frame measured; without noise the lag is the localiser's and the filter's alone
            o.markers = {{1, 0.3f, {{-0.6f, 1.2f, -8.0f}, yaw_quat(20)}}, {2, 0.3f, {{0.6f, 1.2f, -8.4f}, yaw_quat(-15)}}, {3, 0.3f, {{0.0f, 1.7f, -9.0f}, yaw_quat(0)}}};
            o.yaw = 0;
            o.travel = {0, 0};
            o.world.detection_noise_px = 0, o.world.pose_noise_m = 0, o.world.pose_noise_deg = 0;
            if (yaw_ramp != 0) o.world.drift_yaw = 0.5f;
            else o.world.drift = {0.1f, 0, 0};
            const Ride ride = make_ride(o);
            ar::RouteOptions ro;
            ro.filter = filtered != 0;
            const ar::RouteReplay r = replay(ride, ro);
            std::vector<double> lag;
            for (const ar::RouteFrame& f : r.frames) {
                const ar::Pose* e = ride.truth.at(f.timestamp_ns);
                if (e == nullptr || !f.visible || f.measured == 0 || f.timestamp_ns < at_s(8)) continue;
                if (yaw_ramp != 0) {
                    lag.push_back(std::remainder(ar::alignment_of(*e).yaw - ar::alignment_of(f.alignment).yaw, 2 * kPi) * 180 / kPi / 0.5 * 1000);
                    continue;
                }
                const ar::MarkerPlacement* near = nullptr;
                for (const ar::MarkerPlacement& m : o.markers)
                    if (near == nullptr || distance(m.pose.position, f.sensor.position) < distance(near->pose.position, f.sensor.position)) near = &m;
                lag.push_back((static_cast<double>(ar::apply(*e, near->pose.position).x) - static_cast<double>(ar::apply(f.alignment, near->pose.position).x)) / 0.1 * 1000);
            }
            const double median = ar::quantiles(lag).p50;
            (yaw_ramp != 0 ? (filtered != 0 ? out.yaw_ms : out.yaw_raw_ms) : (filtered != 0 ? out.shift_ms : out.shift_raw_ms)) = median;
        }
    return out;
}

}  // namespace

// The one-euro filter's ramp lag is 1 / (2 pi (min_cutoff + beta |speed|)) at the true speed at 30 and at 60 frames a second alike, and the
// yaw prior adds none; the jitter under the default shake is stated for both rates.
JAGE_TEST(route, the_filter_lags_a_ramp_as_stated_at_30_and_60_frames_a_second) {
    const ar::RouteOptions d{};
    const double shift_stated = 1000 / (2 * kPi * (static_cast<double>(d.min_cutoff_hz) + static_cast<double>(d.beta) * 0.1));
    const double yaw_stated = 1000 / (2 * kPi * (static_cast<double>(d.yaw_min_cutoff_hz) + static_cast<double>(d.yaw_beta) * 0.5 * kPi / 180));
    RampLag at[2];
    double jitter[2][2]{};
    const std::uint32_t rates[2] = {30, 60};
    for (int i = 0; i < 2; ++i) {
        at[i] = ramp_lag(rates[i]);
        ar::RideOptions o = base_ride(20 * rates[i]);
        o.fps = rates[i];
        o.world.drift = {0.02f, 0, 0.01f};
        o.world.drift_yaw = 0.05f;
        const Ride ride = make_ride(o);
        ar::RouteOptions off;
        off.filter = false;
        jitter[i][0] = ar::route_metrics(replay(ride), map_of(o.markers), &ride.truth, {}).jitter_px.p95;
        jitter[i][1] = ar::route_metrics(replay(ride, off), map_of(o.markers), &ride.truth, {}).jitter_px.p95;
        std::printf("route: %u frames a second: ramp lag against the truth %.0f ms shift (%.0f unfiltered, filter stated %.0f), %.0f ms yaw (%.0f unfiltered, filter stated %.0f); "
                    "jitter p95 %.2f px filtered, %.2f unfiltered\n",
                    rates[i], at[i].shift_ms, at[i].shift_raw_ms, shift_stated, at[i].yaw_ms, at[i].yaw_raw_ms, yaw_stated, jitter[i][0], jitter[i][1]);
    }
    for (int i = 0; i < 2; ++i) {
        JAGE_CHECK(std::fabs(at[i].shift_ms - at[i].shift_raw_ms - shift_stated) <= 0.1 * shift_stated);
        JAGE_CHECK(std::fabs(at[i].yaw_ms - at[i].yaw_raw_ms - yaw_stated) <= 0.1 * yaw_stated);
        JAGE_CHECK(jitter[i][0] < jitter[i][1]);
    }
}

// Markers out of sight for 4 s while ARCore's world turns 0.5 degrees a second unseen: without noise the first measurements after the gap
// are not pulled back to the stale prior.
JAGE_TEST(route, a_measurement_after_a_gap_is_not_pulled_to_the_last_one) {
    double worst[2]{};
    for (int far = 0; far < 2; ++far) {
        ar::RideOptions o = base_ride(450);
        const float z = far != 0 ? 16.0f : 8.0f;
        o.markers = {{1, 0.3f, {{-0.6f, 1.2f, -z}, yaw_quat(20)}}, {2, 0.3f, {{0.6f, 1.2f, -z - 0.4f}, yaw_quat(-15)}}};
        o.yaw = 0;
        o.travel = {0, 0};
        o.world.drift_yaw = 0.5f;
        // without noise any error left is the prior's pull
        o.world.detection_noise_px = 0, o.world.pose_noise_m = 0, o.world.pose_noise_deg = 0;
        const Ride ride = make_ride(o);
        auto rec = std::make_shared<ar::Recording>(*ride.recording);
        for (ar::RecordedFrame& rf : rec->frames)
            if (rf.frame.timestamp_ns >= at_s(6) && rf.frame.timestamp_ns < at_s(10)) rf.detections.clear();
        const ar::RouteReplay r = replay_of(rec, o.markers, {}, 1, 0);
        for (const ar::RouteMeasurement& m : r.measurements) {
            if (!m.accepted || m.timestamp_ns < at_s(10) || m.timestamp_ns > at_s(10.5)) continue;
            const double e = std::fabs(std::remainder(m.alignment.yaw - ar::alignment_of(*ride.truth.at(m.timestamp_ns)).yaw, 2 * kPi)) * 180 / kPi;
            worst[far] = std::max(worst[far], e);
        }
    }
    std::printf("route: after a 4 s gap with a 2 degree unseen turn, measurements within 0.5 s off by %.3f deg at 8 m, %.3f deg at 16 m at most\n", worst[0], worst[1]);
    JAGE_CHECK(worst[0] < 0.1 && worst[1] < 0.1);
}

// A detection delivered frames after its image is solved in the world of its own frame: a known 3 degree turn of ARCore's world between
// the image and the delivery does not bend the measurement.
JAGE_TEST(route, a_late_detection_is_solved_in_the_world_of_its_frame) {
    ar::RideOptions o = base_ride(150);
    o.markers = {{1, 0.3f, {{-1.0f, 1.2f, -10.0f}, yaw_quat(30)}}, {2, 0.3f, {{-1.4f, 1.2f, -10.3f}, yaw_quat(30)}}};
    o.yaw = 0;
    o.world.jumps = {{2.0f, {}, 3.0f, true}};
    const Ride ride = make_ride(o);
    // the pair localises, then only marker 1 is seen: one marker, whose yaw the prior weighs
    auto rec = std::make_shared<ar::Recording>(*ride.recording);
    for (ar::RecordedFrame& rf : rec->frames)
        if (rf.frame.timestamp_ns >= at_s(1.0)) std::erase_if(rf.detections, [](const ar::Detection& d) { return d.id == 2; });
    const ar::RouteReplay r = replay_of(rec, o.markers, {}, 1, 6);
    // the same ride without the turn: the noise is the same per frame, so its measurements are the reference
    ar::RideOptions calm_o = o;
    calm_o.world.jumps = {{2.0f, {}, 0, true}};
    const Ride calm = make_ride(calm_o);
    auto calm_rec = std::make_shared<ar::Recording>(*calm.recording);
    for (ar::RecordedFrame& rf : calm_rec->frames)
        if (rf.frame.timestamp_ns >= at_s(1.0)) std::erase_if(rf.detections, [](const ar::Detection& d) { return d.id == 2; });
    const ar::RouteReplay c = replay_of(calm_rec, o.markers, {}, 1, 6);
    double worst = 0;
    std::uint32_t n = 0;
    for (const ar::RouteMeasurement& m : r.measurements) {
        if (!m.accepted || m.timestamp_ns >= at_s(1.99) || m.delivered_ns < at_s(1.99)) continue;
        for (const ar::RouteMeasurement& k : c.measurements)
            if (k.accepted && k.timestamp_ns == m.timestamp_ns) {
                ++n;
                worst = std::max(worst, std::fabs(std::remainder(m.alignment.yaw - k.alignment.yaw, 2 * kPi)) * 180 / kPi);
            }
    }
    std::printf("route: %u measurements of images before a 3 degree turn delivered after it, yaw %.3f deg off the same ride's without the turn at most\n", n, worst);
    JAGE_CHECK(n >= 1 && worst < 0.05);
}

// A detection of a tracking frame delivered in a frame that does not track still places the route once tracking returns.
JAGE_TEST(route, a_measurement_delivered_while_not_tracking_holds_after_tracking_returns) {
    ar::RideOptions o = base_ride(150);
    o.yaw = 0;
    o.markers = {{1, 0.3f, {{-1.0f, 1.2f, -12.0f}, yaw_quat(30)}}, {2, 0.3f, {{-1.4f, 1.2f, -12.3f}, yaw_quat(30)}}};
    // an unseen 0.3 m jump the frame before a one-frame loss; that frame's detection reaches the localiser in the loss
    o.world.jumps = {{1.95f, {0.3f, 0, 0}, 0, false}};
    o.world.lost = {{2.0f, 2.03f}};
    const Ride ride = make_ride(o);
    ar::RouteOptions unfiltered;
    unfiltered.filter = false;
    const ar::RouteReplay r = replay_of(without_detections(ride, 2.0), o.markers, unfiltered, 1, 2);
    double worst = 0;
    std::uint64_t shown = 0;
    for (const ar::RouteFrame& f : r.frames) {
        if (!f.visible || f.timestamp_ns < at_s(2.1)) continue;
        ++shown;
        for (const ar::MarkerPlacement& m : o.markers) worst = std::max(worst, distance(ar::apply(f.alignment, m.pose.position), ar::apply(*ride.truth.at(f.timestamp_ns), m.pose.position)));
    }
    std::uint32_t late = 0;
    for (const ar::RouteMeasurement& m : r.measurements) late += m.accepted && m.timestamp_ns < at_s(1.99) && m.delivered_ns >= at_s(1.99) ? 1u : 0u;
    std::printf("route: after a measurement delivered in a one-frame loss (%u such), %llu frames shown, stations within %.2f cm\n", late, static_cast<unsigned long long>(shown), worst * 100);
    JAGE_CHECK(late == 1);
    JAGE_CHECK(shown > 20 && worst < 0.05);
    // a known 3 degree turn in the loss moves the anchors: the measurements after it keep their yaw (the prior moved once, not twice)
    ar::RideOptions k = o;
    k.world.jumps = {{2.01f, {0.3f, 0, 0}, 3.0f, true}};
    k.world.detection_noise_px = 0, k.world.pose_noise_m = 0, k.world.pose_noise_deg = 0;
    const Ride kr = make_ride(k);
    const ar::RouteReplay kn = replay_of(kr.recording, k.markers, unfiltered, 1, 2);
    double yaw_off = 0;
    std::uint32_t after = 0;
    for (const ar::RouteMeasurement& m : kn.measurements) {
        if (!m.accepted || m.timestamp_ns < at_s(2.1)) continue;
        ++after;
        yaw_off = std::max(yaw_off, std::fabs(std::remainder(m.alignment.yaw - ar::alignment_of(*kr.truth.at(m.timestamp_ns)).yaw, 2 * kPi)) * 180 / kPi);
    }
    std::printf("route: a known 3 degree turn in that loss: %u measurements after it, yaw off by %.3f deg at most\n", after, yaw_off);
    JAGE_CHECK(after > 20 && yaw_off < 0.05);
}

// After a loss ARCore tracks in a new map with the old anchors paused: a marker measured then anchors the route again, so the content shows.
JAGE_TEST(route, a_marker_measured_while_the_old_anchors_are_paused_anchors_the_route_again) {
    ar::RideOptions o = base_ride(150);
    o.markers = {{1, 0.3f, {{-2.0f, 1.2f, -22.0f}, yaw_quat(30)}}, {2, 0.3f, {{-2.4f, 1.2f, -22.3f}, yaw_quat(30)}}};
    o.world.lost = {{2.0f, 2.5f, 3.5f}};
    o.world.jumps = {{2.2f, {0.4f, 0, 0.3f}, 3.0f, true}};
    const Ride ride = make_ride(o);
    const ar::RouteReplay r = replay(ride);
    const ar::Vec3 content{-2.2f, 1.2f, -22.15f};
    std::uint64_t window = 0, shown = 0, measured = 0;
    double worst = 0;
    for (const ar::RouteFrame& f : r.frames) {
        if (!f.tracking || f.timestamp_ns < at_s(2.55) || f.timestamp_ns >= at_s(3.45)) continue;
        ++window, measured += f.measured;
        if (!f.visible) continue;
        ++shown;
        worst = std::max(worst, distance(ar::apply(f.alignment, content), ar::apply(*ride.truth.at(f.timestamp_ns), content)));
    }
    std::printf("route: anchors paused after a loss: %llu tracking frames, %llu measurements, %llu shown, content within %.2f cm\n", static_cast<unsigned long long>(window),
                static_cast<unsigned long long>(measured), static_cast<unsigned long long>(shown), worst * 100);
    JAGE_CHECK(measured > 5 && shown + 5 >= window && worst < 0.1);
}

// A recording with half-size images replayed with a detector: the corners reach the localiser in the pixels of the frame's intrinsics.
JAGE_TEST(route, a_half_image_recording_replayed_with_a_detector_localises_as_the_full_one) {
    ar::RideOptions o = base_ride(120);
    o.images = true;
    o.truth_detections = 0;
    o.markers = {{1, 0.3f, {{-1.0f, 1.2f, -8.0f}, yaw_quat(30)}}, {2, 0.3f, {{-1.4f, 1.2f, -8.3f}, yaw_quat(30)}}};
    o.yaw = 0;
    const Ride ride = make_ride(o);
    auto half = std::make_shared<ar::Recording>(*ride.recording);
    for (ar::RecordedFrame& rf : half->frames) {
        const std::uint32_t w = rf.image_width / 2, h = rf.image_height / 2;
        std::vector<std::uint8_t> small(static_cast<std::size_t>(w) * h);
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::size_t a = static_cast<std::size_t>(2 * y) * rf.image_width + 2 * x, b = a + rf.image_width;
                small[static_cast<std::size_t>(y) * w + x] = static_cast<std::uint8_t>((rf.luminance[a] + rf.luminance[a + 1] + rf.luminance[b] + rf.luminance[b + 1] + 2) / 4);
            }
        rf.luminance = std::move(small), rf.image_width = w, rf.image_height = h;
    }
    auto run = [&](std::shared_ptr<const ar::Recording> data) {
        ar::RouteReplayOptions ro;
        ro.data = std::move(data);
        ro.map = map_of(o.markers);
        ro.oracle = o.markers;
        ar::RouteReplay r;
        std::string error;
        JAGE_CHECK(ar::replay_route(ro, r, error) == ar::Status::Ok);
        std::vector<ar::Vec3> markers;
        for (const ar::MarkerPlacement& m : o.markers) markers.push_back(m.pose.position);
        std::vector<double> e;
        for (const ar::PlacementError& p : ar::placement_errors(r, ride.truth, markers, 12)) e.push_back(p.metres * 100);
        return std::make_pair(r.stats.measurements, ar::quantiles(e));
    };
    const auto full = run(ride.recording), small = run(half);
    std::printf("route: oracle over full images %llu measurements, stations p50 %.2f max %.2f cm; over half images %llu, p50 %.2f max %.2f cm\n",
                static_cast<unsigned long long>(full.first), full.second.p50, full.second.max, static_cast<unsigned long long>(small.first), small.second.p50, small.second.max);
    JAGE_CHECK(full.first > 20 && small.first > 10 && small.second.p50 < 3 && small.second.max < 15);
}

// jage ar metrics without truth on detections at 10 Hz: the jitter and the bands read the detections the recording has.
JAGE_TEST(route, metrics_read_detections_below_the_frame_rate) {
    const Ride ride = make_ride(base_ride(450));
    auto rec = std::make_shared<ar::Recording>(*ride.recording);
    for (std::size_t i = 0; i < rec->frames.size(); ++i)
        if (i % 3 != 0) rec->frames[i].detections.clear();
    const ar::RouteMetrics m = ar::route_metrics(replay_of(rec, ride.options.markers), map_of(ride.options.markers), nullptr, {});
    std::uint64_t chunks = 0;
    for (const ar::ResidualBand& b : m.bands) chunks += b.chunks;
    std::printf("route: detections at 10 Hz without truth: %llu corner residuals, jitter n %llu p95 %.2f px, band chunks %llu\n", static_cast<unsigned long long>(m.corner_residual_px.n),
                static_cast<unsigned long long>(m.jitter_px.n), m.jitter_px.p95, static_cast<unsigned long long>(chunks));
    JAGE_CHECK(m.corner_residual_px.n > 50 && m.jitter_px.n >= 45 && chunks > 0);
}

// The corner residual compares each detection with the alignment held for its own frame: a known jump of ARCore's world between two frames,
// which the anchors carry, is no residual.
JAGE_TEST(route, metrics_corner_residual_is_not_raised_by_a_known_jump) {
    ar::RideOptions o = base_ride(450);
    const Ride calm = make_ride(o);
    o.world.jumps = {{4.0f, {0.36f, 0, 0}, 2.0f, true}, {9.0f, {-0.3f, 0, 0.2f}, -2.0f, true}};
    const Ride jumpy = make_ride(o);
    const ar::RouteMetrics a = ar::route_metrics(replay(calm), map_of(o.markers), nullptr, {}), b = ar::route_metrics(replay(jumpy), map_of(o.markers), nullptr, {});
    std::printf("route: corner residual max %.2f px without jumps, %.2f with two known jumps (p95 %.2f, %.2f)\n", a.corner_residual_px.max, b.corner_residual_px.max, a.corner_residual_px.p95,
                b.corner_residual_px.p95);
    JAGE_CHECK(a.corner_residual_px.n > 50 && b.corner_residual_px.n > 50 && b.corner_residual_px.max <= a.corner_residual_px.max + 2);
}

// The readers of untrusted files refuse what does not fit a float: a size or sigma out of range, an underflowing size, a huge position.
JAGE_TEST(route, the_map_and_truth_readers_refuse_numbers_a_float_cannot_hold) {
    auto one = [](const std::string& size, const std::string& position, const std::string& more) {
        return "{\"markers\":[{\"id\":1,\"size\":" + size + ",\"position\":[" + position + "],\"rotation\":[0,0,0,1]" + more + "}]}";
    };
    const std::string good = one("0.15", "0,1,-5", "");
    ar::MarkerMap map;
    std::string error;
    JAGE_CHECK(ar::parse_marker_map(good, map, error) == ar::Status::Ok);
    std::uint32_t refused = 0;
    for (const std::string& bad : {one("1e100", "0,1,-5", ""), one("1e-100", "0,1,-5", ""), one("1e400", "0,1,-5", ""), one("0.15", "1e100,1,-5", ""),
                                   one("0.15", "0,1,-5", ",\"sigma_position\":1e100"), one("0.15", "0,1,-5", ",\"sigma_yaw\":1e100")}) {
        const ar::Status s = ar::parse_marker_map(bad, map, error);
        refused += s == ar::Status::Corrupt ? 1u : 0u;
        if (s == ar::Status::Ok)
            for (const ar::MapMarker& m : map.markers)
                std::printf("route: accepted a marker of size %g, sigma %g %g, at %g\n", static_cast<double>(m.size), static_cast<double>(m.sigma_position), static_cast<double>(m.sigma_yaw),
                            static_cast<double>(m.pose.position.x));
    }
    std::string truth = good;
    truth.replace(truth.rfind('}'), 1, ",\"frames\":[{\"t\":1000000000,\"alignment\":[0,1e300,0,0]}]}");
    ar::RideTruth t;
    refused += ar::parse_ride_truth(truth, t, error) == ar::Status::Corrupt ? 1u : 0u;
    std::printf("route: %u of 7 out-of-range files refused\n", refused);
    JAGE_CHECK(refused == 7);
}

// jage ar refuses an option value that is not a whole number or a finite number, before it reads any file.
JAGE_TEST(route, the_ar_command_refuses_option_values_that_are_not_numbers) {
    const jage::core::Command* ar_command = jage::core::find_command("ar");
    JAGE_CHECK(ar_command != nullptr);
    const std::vector<std::vector<std::string_view>> cases = {{"route", "none.jagear", "--map", "none.json", "--beta", "inf"},
                                                              {"route", "none.jagear", "--map", "none.json", "--prior-yaw", "foo"},
                                                              {"route", "none.jagear", "--map", "none.json", "--window", "-5"},
                                                              {"metrics", "none.jagear", "--map", "none.json", "--range", "1e99"}};
    std::uint32_t refused = 0;
    for (const std::vector<std::string_view>& args : cases) refused += jage::core::run_command(*ar_command, args) == 2 ? 1u : 0u;
    std::printf("route: %u of %zu option values that are not numbers refused as usage\n", refused, cases.size());
    JAGE_CHECK(refused == cases.size());
}

// Review measurements: rolling shutter under shake, a station far from the route origin, one oblique marker.
JAGE_TEST(route, review_measurements_of_rolling_shutter_far_stations_and_one_oblique_marker) {
    for (const float scale : {1.0f, 4.0f})
        for (const std::int64_t skew : {std::int64_t{0}, std::int64_t{24400000}}) {
            ar::RideOptions o = base_ride(600);
            o.rolling_shutter_ns = skew;
            o.shake.scale = scale;
            o.world.drift = {0.02f, 0, 0.01f};
            const Ride ride = make_ride(o);
            const ar::RouteReplay r = replay(ride);
            const ar::RouteMetrics m = ar::route_metrics(r, map_of(o.markers), &ride.truth, {});
            std::printf("route: review: shake x%.0f, rolling shutter %.1f ms: %llu measurements, %llu held back, %llu snaps, %llu rejected; jitter p95 %.2f px, stations p95 %.2f cm\n",
                        static_cast<double>(scale), static_cast<double>(skew) / 1e6, static_cast<unsigned long long>(r.stats.measurements), static_cast<unsigned long long>(r.stats.held_back),
                        static_cast<unsigned long long>(r.stats.snaps), static_cast<unsigned long long>(r.stats.rejected), m.jitter_px.p95, m.station_error_cm.p95);
        }
    for (const float d : {12.0f, 60.0f, 150.0f, 300.0f}) {
        ar::RideOptions o = station_ride(d, 120);
        o.world.jumps = {{0.0f, {3.0f, 0, -2.0f}, 40.0f, false}};
        const Ride ride = make_ride(o);
        const ar::RouteReplay r = replay(ride);
        double first = -1;
        for (const ar::RouteFrame& f : r.frames)
            if (first < 0 && f.localised) first = static_cast<double>(f.timestamp_ns - kStart) / 1e6;
        std::printf("route: review: a station %.0f m from the origin: %llu ambiguous frames, localised at %.0f ms, %llu acquisitions\n", static_cast<double>(d),
                    static_cast<unsigned long long>(r.stats.ambiguous), first, static_cast<unsigned long long>(r.stats.acquisitions));
    }
    for (const float noise : {0.3f, 0.5f, 1.0f})
        for (const float dist : {7.0f, 10.0f}) {
            ar::RideOptions o = base_ride(200);
            o.yaw = 0;
            o.speed = 0.5f;
            o.world.detection_noise_px = noise;
            o.markers = {{5, 0.15f, {{0.0f, 1.2f, -dist}, yaw_quat(30)}}};
            const Ride ride = make_ride(o);
            const ar::RouteReplay r = replay(ride);
            std::uint64_t wrong = 0, accepted = 0;
            for (const ar::RouteMeasurement& m : r.measurements)
                if (m.accepted) ++accepted, wrong += yaw_error(m.alignment.yaw * 180 / kPi, 0) > 8 ? 1u : 0u;
            std::printf("route: review: one 0.15 m marker turned 30 deg at %.0f m, %.1f px noise: %llu accepted, %llu on the wrong branch, %llu ambiguous frames\n", static_cast<double>(dist),
                        static_cast<double>(noise), static_cast<unsigned long long>(accepted), static_cast<unsigned long long>(wrong), static_cast<unsigned long long>(r.stats.ambiguous));
        }
}

// Two routes: the system drives the first enabled one; disabling the hidden one gives its children back at once, as with one route.
JAGE_TEST(route, disabling_one_of_two_routes_gives_its_hidden_children_back) {
    ar::link_ar_components();
    ar::RideOptions o = base_ride(120);
    const std::string ride = "route-two-ride.jagear", map = "route-two-map.json";
    JAGE_CHECK(ar::write_recording(ride, ar::synthesize_ride(o)) == ar::Status::Ok);
    JAGE_CHECK(jage::platform::write_text(map, ar::marker_list_json(o.markers)));
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity e = w.create<ar::ArSession>();
    w.get<ar::ArSession>(e)->backend = ar::BackendKind::Null;
    w.get<ar::ArSession>(e)->recording = jage::schema::intern(ride);
    const jage::ecs::Entity t = w.create<ar::ArMarkerTracker>();
    w.get<ar::ArMarkerTracker>(t)->detector = jage::schema::intern("recorded");
    const jage::ecs::Entity a = w.create<ar::ArRoute, jage::scene::Transform>(), b = w.create<ar::ArRoute, jage::scene::Transform>();
    w.get<ar::ArRoute>(a)->map = jage::schema::intern(map);
    w.get<ar::ArRoute>(b)->map = jage::schema::intern(map);
    const jage::ecs::Entity child = w.create<jage::scene::Transform>();
    JAGE_CHECK(jage::ecs::set_parent(w, child, a));
    sim.run(2);
    const bool hidden_first = !w.enabled(child);
    w.set_enabled(a, false);
    sim.run(1);
    const bool given_back = w.enabled(child);
    std::printf("route: the first route hidden its child %d; disabled while the second runs, its child enabled %d\n", hidden_first ? 1 : 0, given_back ? 1 : 0);
    JAGE_CHECK(hidden_first && given_back);
    ar::release(w);
    (void)jage::platform::remove_file(ride);
    (void)jage::platform::remove_file(map);
}

// Once localised, a map marker that comes into view gets a region before any scan finds it. The oracle costs a 29 ms
// scan per image (the XCover7 figure), so scans run at most every 83 ms within the 0.35 budget.
JAGE_TEST(route, a_localised_route_finds_the_next_markers_in_predicted_regions) {
    ar::RideOptions o = base_ride(450);
    o.images = true;
    o.truth_detections = 0;
    o.image_width = 640, o.image_height = 360;
    for (ar::MarkerPlacement& m : o.markers) m.size = 0.3f;
    const Ride ride = make_ride(o);
    auto run = [&](bool predict, ar::TrackerStats* stats) {
        ar::RouteReplayOptions ro;
        ro.data = ride.recording;
        ro.map = map_of(o.markers);
        ro.oracle = o.markers;
        ro.oracle_ns_per_pixel = 29e6f / (640.0f * 360.0f);
        ro.predict = predict;
        ar::RouteReplay r;
        std::string error;
        JAGE_CHECK(ar::replay_route(ro, r, error) == ar::Status::Ok);
        (void)stats;
        return r;
    };
    const ar::RouteReplay with = run(true, nullptr), without = run(false, nullptr);
    // a marker's entry: the first frame it lies fully in the image with a 16 px edge, after the route showed content
    auto latencies = [&](const ar::RouteReplay& r) {
        std::int64_t shown = -1;
        for (const ar::RouteFrame& f : r.frames)
            if (shown < 0 && f.visible) shown = f.timestamp_ns;
        std::vector<double> out;
        for (const ar::MarkerPlacement& m : o.markers) {
            std::int64_t entry = -1, found = -1;
            for (const ar::RecordedFrame& rf : ride.recording->frames) {
                ar::Vec2 c[4];
                float edge = 0;
                if (entry < 0 && ar::marker_in_frame(m, rf.frame, c, edge) && edge >= 16) entry = rf.frame.timestamp_ns;
            }
            for (const ar::Detection& d : r.detections)
                if (d.id == m.id && (found < 0 || d.frame_timestamp_ns < found)) found = d.frame_timestamp_ns;
            if (shown < 0 || entry <= shown || found < 0) continue;
            out.push_back(static_cast<double>(found - entry) / 1e6);
        }
        return out;
    };
    const std::vector<double> a = latencies(with), b = latencies(without);
    const ar::Quantiles qa = ar::quantiles(a), qb = ar::quantiles(b);
    std::printf("route: markers entering after content showed: %llu; entry to first detection with predicted regions median %.1f max %.1f ms, without %.1f max %.1f ms\n",
                static_cast<unsigned long long>(qa.n), qa.p50, qa.max, qb.p50, qb.max);
    double sa = 0, sb = 0;
    for (const double v : a) sa += v;
    for (const double v : b) sb += v;
    std::printf("route: mean %.1f ms with, %.1f ms without\n", sa / static_cast<double>(std::max<std::size_t>(1, a.size())), sb / static_cast<double>(std::max<std::size_t>(1, b.size())));
    JAGE_CHECK(qa.n >= 3 && qa.n == qb.n && qa.max == 0 && qb.max > 0);
}
