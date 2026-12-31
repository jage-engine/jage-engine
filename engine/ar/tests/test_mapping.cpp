// jage::ar mapping: a marker map from two passes against the truth, the mapping capture, and the check of a third pass (manual 40, "Mapping").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/ar/mapping.hpp"
#include "jage/ar/recording.hpp"
#include "jage/ar/ride.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace ar = jage::ar;

namespace {

constexpr double kPi = 3.14159265358979323846;

// A pass along the route: 1 % drift of the 3.5 m/s in a direction of its own, 0.002 degrees per second of yaw, noise like the R5 rides.
ar::RideOptions pass(const std::vector<ar::MarkerPlacement>& markers, double direction_deg, std::uint32_t frames) {
    ar::RideOptions o;
    o.frames = frames;
    o.images = false;
    o.truth_detections = 16;
    o.markers = markers;
    double s = 0, c = 0;
    jage::core::detmath::sincos(direction_deg * kPi / 180, s, c);
    o.world.drift = {static_cast<float>(0.035 * c), 0, static_cast<float>(0.035 * s)};
    o.world.drift_yaw = 0.02f;
    o.world.detection_noise_px = 0.3f;
    o.world.pose_noise_m = 0.0005f;
    o.world.pose_noise_deg = 0.02f;
    return o;
}

ar::MarkerMap truth_of(const std::vector<ar::MarkerPlacement>& markers) {
    ar::MarkerMap m;
    std::string error;
    (void)ar::parse_marker_map(ar::marker_list_json(markers), m, error);
    return m;
}

void print(const char* what, const ar::Quantiles& q) {
    std::printf("mapping: %s n %llu p50 %.3f p95 %.3f max %.3f\n", what, static_cast<unsigned long long>(q.n), q.p50, q.p95, q.max);
}

struct TwoPasses {
    std::vector<ar::MarkerPlacement> markers = ar::route_markers(10, 20);
    ar::Recording first, second;
    TwoPasses() {
        first = ar::synthesize_ride(pass(markers, 30, 900));
        // the second pass starts in a world of its own, turned and shifted against the first
        ar::RideOptions o = pass(markers, 160, 900);
        o.world.jumps = {{0.0f, {2.0f, 0, -1.0f}, 25.0f, false}};
        second = ar::synthesize_ride(o);
    }
};

}  // namespace

// Acceptance: 10 markers, 1 % drift, 2 passes; the map against the truth (2 cm at a station, 0.5 degrees in the median).
JAGE_TEST(mapping, two_passes_with_one_percent_drift_map_ten_markers_within_two_cm_at_each_station_and_half_a_degree_in_the_median) {
    const TwoPasses rides;
    const std::vector<ar::MappingPass> passes{ar::mapping_pass(rides.first, "first"), ar::mapping_pass(rides.second, "second")};
    ar::MapBuildResult r;
    std::string error;
    JAGE_CHECK(ar::build_marker_map(passes, {}, r, error) == ar::Status::Ok);
    const ar::MapAccuracy a = ar::compare_maps(r.map, truth_of(rides.markers));
    std::printf("mapping: %zu markers, %u visits, %u edges, %u removed, edge rms %.2f sigma, corner rms %.3f px, %.1f + %.1f + %.1f ms\n", r.map.markers.size(), r.visits, r.edges,
                r.edges_removed, r.edge_rms, r.corner_rms_px, static_cast<double>(r.visits_ns) / 1e6, static_cast<double>(r.graph_ns) / 1e6, static_cast<double>(r.refine_ns) / 1e6);
    print("station pair cm", a.pair_cm);
    print("station pair deg", a.pair_deg);
    print("marker yaw deg after the fit", a.yaw_deg);
    print("marker position cm after the fit", a.position_cm);
    print("between stations cm per m", a.far_cm_per_m);
    ar::MappingOptions plain;
    plain.refine = false;
    ar::MapBuildResult u;
    JAGE_CHECK(ar::build_marker_map(passes, plain, u, error) == ar::Status::Ok);
    const ar::MapAccuracy b = ar::compare_maps(u.map, truth_of(rides.markers));
    print("without the final adjustment: station pair cm", b.pair_cm);
    print("without the final adjustment: marker position cm", b.position_cm);
    const std::string json = ar::marker_map_json(r.map);
    std::printf("mapping: map hash %016llx\n", static_cast<unsigned long long>(jage::core::xxh64(json.data(), json.size(), 0)));
    JAGE_CHECK(a.markers == 10 && r.issues.empty());
    JAGE_CHECK(a.pair_cm.max <= 2 && a.yaw_deg.p50 <= 0.5 && a.pair_deg.p50 <= 0.5 && a.far_cm_per_m.max <= 1);
    JAGE_CHECK(jage::core::xxh64(json.data(), json.size(), 0) == 0xc934c75d2d6fb868ull);
}

// The mapping capture keeps frames and detections and nothing else, and the map it gives is the full recording's.
JAGE_TEST(mapping, the_mapping_capture_records_what_map_build_reads_and_nothing_else) {
    const TwoPasses rides;
    ar::Recording full = rides.first;
    // what a device capture holds beside the frames: an image per frame, planes, points and motion samples
    full.images = ar::CaptureImages::Full;
    for (ar::RecordedFrame& f : full.frames) {
        f.image_width = 4, f.image_height = 2;
        f.luminance.assign(8, 100);
        f.points.push_back({1, {0, 0, -2}, 0.5f});
        f.imu.push_back({ar::ImuKind::Gyroscope, f.frame.timestamp_ns, {0, 0, 1}});
    }
    const auto data = std::make_shared<const ar::Recording>(full);
    ar::Session session;
    ar::SessionConfig config;
    config.backend = ar::BackendKind::Null;
    config.data = data;
    JAGE_CHECK(session.open(config) == ar::Status::Ok && session.resume() == ar::Status::Ok);
    const std::string path = "mapping-capture.jagear";
    ar::CaptureOptions co;
    co.mapping = true;
    JAGE_CHECK(session.start_capture(path, co) == ar::Status::Ok);
    ar::MarkerTracker tracker;
    ar::TrackerOptions to;
    to.lockstep = true;
    JAGE_CHECK(tracker.start(session, {}, to) == ar::Status::Ok);
    std::int64_t clock = 0;
    while (session.state() == ar::SessionState::Running) {
        (void)session.update(clock += 1000000000 / 60);
        tracker.update();
    }
    tracker.stop();
    JAGE_CHECK(session.stop_capture() == ar::Status::Ok);
    ar::Recording got;
    std::string error;
    JAGE_CHECK(ar::read_recording(path, got, error) == ar::Status::Ok);
    std::uint64_t frames = 0, detections = 0, other = 0, in = 0;
    for (const ar::RecordedFrame& f : got.frames) {
        ++frames;
        detections += f.detections.size();
        other += f.luminance.size() + f.planes.size() + f.points.size() + f.anchors.size() + f.imu.size() + f.taps.size();
    }
    for (const ar::RecordedFrame& f : full.frames) in += f.detections.size();
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(jage::platform::read_file(path, bytes));
    std::printf("mapping: capture %llu frames, %llu detections of %llu, %llu other records, %zu bytes (%.0f per frame) against %zu of the full recording\n",
                static_cast<unsigned long long>(frames), static_cast<unsigned long long>(detections), static_cast<unsigned long long>(in), static_cast<unsigned long long>(other),
                bytes.size(), static_cast<double>(bytes.size()) / static_cast<double>(frames), ar::encode_recording(full).size());
    JAGE_CHECK(got.images == ar::CaptureImages::None && frames == full.frames.size() && detections == in && other == 0);
    const std::vector<ar::MappingPass> a{ar::mapping_pass(got, "capture"), ar::mapping_pass(rides.second, "second")};
    const std::vector<ar::MappingPass> b{ar::mapping_pass(full, "full"), ar::mapping_pass(rides.second, "second")};
    ar::MapBuildResult ra, rb;
    JAGE_CHECK(ar::build_marker_map(a, {}, ra, error) == ar::Status::Ok && ar::build_marker_map(b, {}, rb, error) == ar::Status::Ok);
    JAGE_CHECK(ar::marker_map_json(ra.map) == ar::marker_map_json(rb.map));
    ar::MappingPass streamed;
    JAGE_CHECK(ar::read_mapping_pass(path, streamed, error) == ar::Status::Ok && streamed.frames.size() == a[0].frames.size() && streamed.detections.size() == a[0].detections.size());
    (void)jage::platform::remove_file(path);
}

// Acceptance: a third pass with one marker moved 0.5 m and one id printed twice is reported with the ids and the sizes.
JAGE_TEST(mapping, a_third_pass_with_a_moved_marker_and_a_duplicated_id_is_reported_by_the_check) {
    const TwoPasses rides;
    const std::vector<ar::MappingPass> passes{ar::mapping_pass(rides.first, "first"), ar::mapping_pass(rides.second, "second")};
    ar::MapBuildResult built;
    std::string error;
    JAGE_CHECK(ar::build_marker_map(passes, {}, built, error) == ar::Status::Ok);
    std::vector<ar::MarkerPlacement> changed = rides.markers;
    changed[5].pose.position.x += 0.5f;
    ar::MarkerPlacement copy = changed[2];
    copy.pose.position = changed[8].pose.position;
    copy.pose.position.z -= 1.5f;
    changed.push_back(copy);
    const ar::Recording third = ar::synthesize_ride(pass(changed, 250, 900));
    const std::vector<ar::MappingPass> check{ar::mapping_pass(third, "third")};
    ar::MapCheckResult r;
    JAGE_CHECK(ar::check_marker_map(built.map, check, {}, r, error) == ar::Status::Ok);
    std::uint32_t moved = 0, duplicate = 0, other = 0;
    for (const ar::MapIssue& i : r.issues) {
        std::printf("mapping: %s id %u %.3f m %.2f deg at %.2f,%.2f,%.2f\n", std::string(ar::issue_name(i.kind)).c_str(), i.id, i.metres, i.degrees, static_cast<double>(i.at.x),
                    static_cast<double>(i.at.y), static_cast<double>(i.at.z));
        if (i.kind == ar::MapIssue::Kind::Moved && i.id == 5 && std::fabs(i.metres - 0.5) < 0.1) ++moved;
        else if (i.kind == ar::MapIssue::Kind::Duplicate && i.id == 2) ++duplicate;
        else ++other;
    }
    print("visits that agree, m", r.agreement_m);
    JAGE_CHECK(moved == 1 && duplicate == 1 && other == 0);
    // the unchanged pass checks clean
    ar::MapCheckResult clean;
    const std::vector<ar::MappingPass> same{ar::mapping_pass(ar::synthesize_ride(pass(rides.markers, 250, 900)), "same")};
    JAGE_CHECK(ar::check_marker_map(built.map, same, {}, clean, error) == ar::Status::Ok);
    print("an unchanged pass, m", clean.agreement_m);
    JAGE_CHECK(clean.issues.empty() && clean.markers_seen == 10);
    // a build that is given the duplicated id leaves that id out and names it
    const std::vector<ar::MappingPass> with{ar::mapping_pass(rides.first, "first"), ar::mapping_pass(third, "third")};
    ar::MapBuildResult b;
    JAGE_CHECK(ar::build_marker_map(with, {}, b, error) == ar::Status::Ok);
    bool named = false, left_out = b.map.find(2) == nullptr;
    // the build names both prints in the route frame: each beside its neighbour in the built map as the truth has them
    auto apart = [&](ar::Vec3 seen, std::uint32_t neighbour, ar::Vec3 truth) {
        const ar::MapMarker* m = b.map.find(neighbour);
        if (m == nullptr) return 1e9;
        const ar::Vec3 t = rides.markers[neighbour].pose.position;
        return std::hypot(static_cast<double>(seen.x) - static_cast<double>(m->pose.position.x) - (static_cast<double>(truth.x) - static_cast<double>(t.x)),
                          static_cast<double>(seen.z) - static_cast<double>(m->pose.position.z) - (static_cast<double>(truth.z) - static_cast<double>(t.z)));
    };
    for (const ar::MapIssue& i : b.issues)
        if (i.kind == ar::MapIssue::Kind::Duplicate && i.id == 2) {
            const double first = std::min(apart(i.at, 3, rides.markers[2].pose.position), apart(i.second, 3, rides.markers[2].pose.position));
            const double second = std::min(apart(i.at, 8, copy.pose.position), apart(i.second, 8, copy.pose.position));
            std::printf("mapping: the build's duplicate prints %.2f m and %.2f m from their places\n", first, second);
            named = first < 0.1 && second < 0.1;
        }
    JAGE_CHECK(named && left_out);
}

// A map built in another map's frame keeps that frame: the shared markers are priors.
JAGE_TEST(mapping, a_build_in_the_frame_of_an_earlier_map_keeps_its_route_frame) {
    const TwoPasses rides;
    const ar::MarkerMap truth = truth_of(rides.markers);
    ar::MappingOptions o;
    o.frame = &truth;
    const std::vector<ar::MappingPass> passes{ar::mapping_pass(rides.second, "second")};
    ar::MapBuildResult r;
    std::string error;
    JAGE_CHECK(ar::build_marker_map(passes, o, r, error) == ar::Status::Ok);
    const ar::MapAccuracy a = ar::compare_maps(r.map, truth);
    std::printf("mapping: in the earlier frame, fit %.3f deg %.3f,%.3f,%.3f m\n", a.fit.yaw * 180 / kPi, a.fit.x, a.fit.y, a.fit.z);
    JAGE_CHECK(std::fabs(a.fit.yaw) < 0.2 * kPi / 180 && std::fabs(a.fit.x) < 0.05 && std::fabs(a.fit.z) < 0.05);
    // one shared marker: the segment's yaw comes from that marker's orientation in the earlier map, not from nothing
    ar::MarkerMap one;
    one.markers.push_back(*truth.find(4));
    o.frame = &one;
    JAGE_CHECK(ar::build_marker_map(passes, o, r, error) == ar::Status::Ok);
    const ar::MapAccuracy b = ar::compare_maps(r.map, truth);
    std::printf("mapping: in the frame of one marker, fit %.3f deg %.3f,%.3f,%.3f m\n", b.fit.yaw * 180 / kPi, b.fit.x, b.fit.y, b.fit.z);
    JAGE_CHECK(std::fabs(b.fit.yaw) < 5 * kPi / 180);
    ar::MarkerMap none;
    none.markers.push_back({999, 0.15f, {}, 0.02f, 1});
    o.frame = &none;
    JAGE_CHECK(ar::build_marker_map(passes, o, r, error) != ar::Status::Ok && !error.empty());
}

// Review of R7: a post turned in place and two prints of one id side by side, both seen in the same images, fail the check.
JAGE_TEST(mapping, a_marker_turned_in_place_or_printed_twice_side_by_side_fails_the_check) {
    const TwoPasses rides;
    const std::vector<ar::MappingPass> passes{ar::mapping_pass(rides.first, "first"), ar::mapping_pass(rides.second, "second")};
    ar::MapBuildResult built;
    std::string error;
    JAGE_CHECK(ar::build_marker_map(passes, {}, built, error) == ar::Status::Ok);
    std::vector<ar::MarkerPlacement> turned = rides.markers;
    double hs = 0, hc = 0;
    jage::core::detmath::sincos(7.5 * kPi / 180, hs, hc);
    turned[7].pose.rotation = ar::compose({{}, {0, static_cast<float>(hs), 0, static_cast<float>(hc)}}, {{}, turned[7].pose.rotation}).rotation;
    ar::MapCheckResult r;
    JAGE_CHECK(ar::check_marker_map(built.map, std::vector<ar::MappingPass>{ar::mapping_pass(ar::synthesize_ride(pass(turned, 250, 900)), "turned")}, {}, r, error) == ar::Status::Ok);
    std::uint32_t found = 0, other = 0;
    for (const ar::MapIssue& i : r.issues) {
        std::printf("mapping: turned pass: %s id %u %.3f m %.2f deg\n", std::string(ar::issue_name(i.kind)).c_str(), i.id, i.metres, i.degrees);
        if (i.kind == ar::MapIssue::Kind::Moved && i.id == 7 && i.degrees > 10) ++found;
        else ++other;
    }
    // a second print of id 2 half a metre beside the first: both in every image that shows one
    std::vector<ar::MarkerPlacement> doubled = rides.markers;
    ar::MarkerPlacement copy = doubled[2];
    copy.pose.position.z -= 0.6f;
    doubled.push_back(copy);
    ar::MapCheckResult d;
    JAGE_CHECK(ar::check_marker_map(built.map, std::vector<ar::MappingPass>{ar::mapping_pass(ar::synthesize_ride(pass(doubled, 250, 900)), "doubled")}, {}, d, error) == ar::Status::Ok);
    std::uint32_t duplicate = 0, else_ = 0;
    for (const ar::MapIssue& i : d.issues) {
        std::printf("mapping: doubled pass: %s id %u %.3f m\n", std::string(ar::issue_name(i.kind)).c_str(), i.id, i.metres);
        if (i.kind == ar::MapIssue::Kind::Duplicate && i.id == 2) ++duplicate;
        else ++else_;
    }
    std::printf("mapping: turned 15 deg in place: %u reported; two prints 0.6 m apart in the same images: %u duplicates\n", found, duplicate);
    JAGE_CHECK(found == 1 && other == 0);
    JAGE_CHECK(duplicate == 1 && else_ == 0);
}
