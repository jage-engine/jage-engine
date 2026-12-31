// jage::ar synthetic rides and added shake (manual 40, "Synthetic rides and added shake").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/ar/inspect.hpp"
#include "jage/ar/recording.hpp"
#include "jage/ar/ride.hpp"
#include "jage/core/hash.hpp"
#include "jage/test/test.hpp"

namespace ar = jage::ar;

namespace {

constexpr double kBackground = 200;

struct Line {
    bool steep = true;  // x = a + b y, else y = a + b x
    double a = 0, b = 0;
};

// The edge from p to q as a line fitted through per-row (or per-column) crossings measured from the coverage sum across the edge.
bool fit_edge(const std::vector<std::uint8_t>& img, std::uint32_t w, std::uint32_t h, ar::Vec2 p, ar::Vec2 q, ar::Vec2 centre, Line& out) {
    const double px = static_cast<double>(p.x), py = static_cast<double>(p.y), qx = static_cast<double>(q.x), qy = static_cast<double>(q.y);
    out.steep = std::fabs(qx - px) < std::fabs(qy - py);
    double s1 = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    const double lo = out.steep ? std::min(py, qy) : std::min(px, qx), hi = out.steep ? std::max(py, qy) : std::max(px, qx);
    for (int t = static_cast<int>(std::ceil(lo + 3)); t <= static_cast<int>(std::floor(hi - 3)); ++t) {
        const double guess = out.steep ? px + (t - py) * (qx - px) / (qy - py) : py + (t - px) * (qy - py) / (qx - px);
        const double inside_dir = out.steep ? static_cast<double>(centre.x) - guess : static_cast<double>(centre.y) - guess;
        const int a = static_cast<int>(std::floor(guess)) - 4, b = static_cast<int>(std::floor(guess)) + 5;
        double sum = 0;
        for (int i = a; i <= b; ++i) {
            const int x = out.steep ? i : t, y = out.steep ? t : i;
            if (x < 0 || y < 0 || x >= static_cast<int>(w) || y >= static_cast<int>(h)) return false;
            sum += (kBackground - img[static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)]) / kBackground;
        }
        const double crossing = inside_dir > 0 ? b + 0.5 - sum : a - 0.5 + sum;
        s1 += 1, sx += t, sy += crossing, sxx += static_cast<double>(t) * t, sxy += t * crossing;
    }
    if (s1 < 4) return false;
    out.b = (s1 * sxy - sx * sy) / (s1 * sxx - sx * sx);
    out.a = (sy - out.b * sx) / s1;
    return true;
}

ar::Vec2 meet(const Line& l, const Line& m) {
    // write both as A x + B y = C
    auto abc = [](const Line& k, double& A, double& B, double& C) {
        if (k.steep) A = 1, B = -k.b, C = k.a;
        else A = -k.b, B = 1, C = k.a;
    };
    double a1, b1, c1, a2, b2, c2;
    abc(l, a1, b1, c1);
    abc(m, a2, b2, c2);
    const double d = a1 * b2 - a2 * b1;
    return {static_cast<float>((c1 * b2 - c2 * b1) / d), static_cast<float>((a1 * c2 - a2 * c1) / d)};
}

// The black square's corners measured in the image, in the order of the projected ones given.
bool measure_corners(const std::vector<std::uint8_t>& img, std::uint32_t w, std::uint32_t h, const ar::Vec2 (&truth)[4], ar::Vec2 (&out)[4]) {
    const ar::Vec2 centre{(truth[0].x + truth[1].x + truth[2].x + truth[3].x) / 4, (truth[0].y + truth[1].y + truth[2].y + truth[3].y) / 4};
    Line edges[4];
    for (int i = 0; i < 4; ++i)
        if (!fit_edge(img, w, h, truth[i], truth[(i + 1) % 4], centre, edges[i])) return false;
    for (int i = 0; i < 4; ++i) out[i] = meet(edges[(i + 3) % 4], edges[i]);
    return true;
}

ar::MarkerBitmap solid() { return {1, 1, {0}}; }

ar::RideOptions plain_ride() {
    ar::RideOptions o;
    o.frames = 91;
    o.image_width = 640;
    o.image_height = 360;
    o.view_width = 360;
    o.view_height = 640;
    o.background = static_cast<std::uint8_t>(kBackground);
    o.exposure_ns = 0;
    o.imu_hz = 200;
    const ar::Vec3 at{1.2f, 1.3f, -14.0f};
    const float turn = 0.35f;  // radians towards the track
    o.markers = {{7, 0.5f, {at, {0, -std::sin(turn / 2), 0, std::cos(turn / 2)}}}};
    o.bitmaps = {solid()};
    return o;
}

double worst(const ar::Vec2 (&a)[4], const ar::Vec2 (&b)[4]) {
    double e = 0;
    for (int i = 0; i < 4; ++i) e = std::max(e, std::hypot(static_cast<double>(a[i].x - b[i].x), static_cast<double>(a[i].y - b[i].y)));
    return e;
}

}  // namespace

// Acceptance: a marker painted by homography from the shaken sensor pose has its black square's corners where the pose and the
// intrinsics project them, within 0.1 pixels, from far (about 20 px) to near (about 60 px).
JAGE_TEST(ride, painted_corners_equal_the_projected_corners_within_a_tenth_of_a_pixel) {
    const ar::RideOptions o = plain_ride();
    const ar::Recording r = ar::synthesize_ride(o);
    JAGE_CHECK(r.frames.size() == 91);
    double largest = 0, smallest_edge = 1e9, largest_edge = 0;
    int measured = 0;
    for (std::size_t n = 0; n < r.frames.size(); n += 15) {
        const ar::RecordedFrame& f = r.frames[n];
        ar::Vec2 truth[4], seen[4];
        JAGE_CHECK(ar::marker_corners(o.markers[0], f.frame.sensor.physical, f.frame.intrinsics, truth));
        JAGE_CHECK(measure_corners(f.luminance, f.image_width, f.image_height, truth, seen));
        largest = std::max(largest, worst(truth, seen));
        const double edge = std::hypot(static_cast<double>(truth[1].x - truth[0].x), static_cast<double>(truth[1].y - truth[0].y));
        smallest_edge = std::min(smallest_edge, edge), largest_edge = std::max(largest_edge, edge);
        ++measured;
    }
    std::printf("ride: %d frames measured, marker edge %.1f to %.1f px, largest corner error %.4f px\n", measured, smallest_edge, largest_edge, largest);
    JAGE_CHECK(measured == 7 && smallest_edge < 25 && largest_edge > 50);
    JAGE_CHECK(largest < 0.1);
}

// Acceptance: the ride is the same bytes on every machine (arm64 and x64 agree, manual 40); the pinned hash is the recording's.
JAGE_TEST(ride, the_default_ride_is_the_same_bytes_on_every_machine) {
    ar::RideOptions o;
    o.frames = 45;
    o.image_width = 320;
    o.image_height = 180;
    o.noise = 2;
    const std::vector<std::uint8_t> bytes = ar::encode_recording(ar::synthesize_ride(o));
    const std::uint64_t hash = jage::core::xxh64(bytes.data(), bytes.size(), 0);
    std::printf("ride: %zu bytes, hash %016llx\n", bytes.size(), static_cast<unsigned long long>(hash));
    ar::Recording back;
    std::string error;
    JAGE_CHECK(ar::decode_recording(bytes, back, error) == ar::Status::Ok && back.frames.size() == 45);
    JAGE_CHECK(hash == 0xdf4e78de40269acbull);
    const ar::MarkerBitmap pattern = ar::marker_pattern(3);
    std::uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    JAGE_CHECK(ar::black_square(pattern, x0, y0, x1, y1) && x0 == 1 && y0 == 1 && x1 == 9 && y1 == 9);
    std::vector<ar::MarkerPlacement> list;
    JAGE_CHECK(ar::parse_marker_list(ar::marker_list_json(ar::default_ride_markers()), list, error) == ar::Status::Ok && list.size() == 6 && list[5].id == 5);
}

// Acceptance: shake added to a recording by K R K^-1 is the shake a ride is painted with: the same poses and motion samples,
// the marker's measured corners at the shaken pose's projection, and recorded detections moved with the image exactly.
JAGE_TEST(ride, added_shake_is_the_painted_shake_for_poses_images_motion_and_detections) {
    ar::RideOptions shaken = plain_ride();
    ar::RideOptions still = plain_ride();
    still.shake = {};
    const ar::Recording painted = ar::synthesize_ride(shaken);
    ar::Recording added = ar::synthesize_ride(still);
    for (ar::RecordedFrame& f : added.frames) {
        ar::Detection d;
        d.frame_timestamp_ns = f.frame.timestamp_ns;
        d.id = 7;
        JAGE_CHECK(ar::marker_corners(still.markers[0], f.frame.sensor.physical, f.frame.intrinsics, d.corners));
        f.detections.push_back(d);
    }
    ar::AddShakeOptions o;
    o.shake = shaken.shake;
    o.blur = false;
    std::string error;
    JAGE_CHECK(ar::add_shake(added, o, error) == ar::Status::Ok);
    double pose = 0, imu = 0, moved = 0, image = 0;
    for (std::size_t n = 0; n < added.frames.size(); ++n) {
        const ar::Frame &a = added.frames[n].frame, &b = painted.frames[n].frame;
        const ar::Quat qa = a.sensor.physical.rotation, qb = b.sensor.physical.rotation, ca = a.camera.rotation, cb = b.camera.rotation;
        for (const float v : {qa.x - qb.x, qa.y - qb.y, qa.z - qb.z, qa.w - qb.w, ca.x - cb.x, ca.y - cb.y, ca.z - cb.z, ca.w - cb.w}) pose = std::max(pose, static_cast<double>(std::fabs(v)));
        JAGE_CHECK(added.frames[n].imu.size() == painted.frames[n].imu.size());
        for (std::size_t i = 0; i < added.frames[n].imu.size(); ++i) {
            const ar::Vec3 u = added.frames[n].imu[i].value, v = painted.frames[n].imu[i].value;
            imu = std::max({imu, static_cast<double>(std::fabs(u.x - v.x)), static_cast<double>(std::fabs(u.y - v.y)), static_cast<double>(std::fabs(u.z - v.z))});
        }
        ar::Vec2 truth[4];
        JAGE_CHECK(ar::marker_corners(shaken.markers[0], a.sensor.physical, a.intrinsics, truth));
        moved = std::max(moved, worst(truth, added.frames[n].detections[0].corners));
        if (n % 15 == 0) {
            ar::Vec2 seen[4];
            JAGE_CHECK(measure_corners(added.frames[n].luminance, added.frames[n].image_width, added.frames[n].image_height, truth, seen));
            image = std::max(image, worst(truth, seen));
        }
    }
    std::printf("ride: added shake against painted: pose %.2e, motion %.2e, detections %.2e px, image corners %.3f px\n", pose, imu, moved, image);
    JAGE_CHECK(pose < 2e-6 && imu < 2e-4 && moved < 2e-3 && image < 0.15);
}

// The white rim of a marker bitmap around its black square is painted as wide as the print has it.
JAGE_TEST(ride, a_markers_white_rim_is_painted_whole) {
    ar::RideOptions o = plain_ride();
    o.bitmaps = {ar::marker_pattern(7)};
    const ar::Recording r = ar::synthesize_ride(o);
    const ar::RecordedFrame& f = r.frames.back();
    ar::Vec2 c[4];
    JAGE_CHECK(ar::marker_corners(o.markers[0], f.frame.sensor.physical, f.frame.intrinsics, c));
    double x[4], y[4];
    for (int i = 0; i < 4; ++i) x[i] = static_cast<double>(c[i].x), y[i] = static_cast<double>(c[i].y);
    const double cx = (x[0] + x[1] + x[2] + x[3]) / 4, cy = (y[0] + y[1] + y[2] + y[3]) / 4;
    int lowest = 255;
    double module = 0;
    for (int i = 0; i < 4; ++i) {
        const int j = (i + 1) % 4;
        const double mx = (x[i] + x[j]) / 2, my = (y[i] + y[j]) / 2, d = std::sqrt((mx - cx) * (mx - cx) + (my - cy) * (my - cy));
        module = std::sqrt((x[j] - x[i]) * (x[j] - x[i]) + (y[j] - y[i]) * (y[j] - y[i])) / 8;
        const double px = mx + (mx - cx) / d * module * 0.6, py = my + (my - cy) / d * module * 0.6;
        lowest = std::min<int>(lowest, f.luminance[static_cast<std::size_t>(py) * f.image_width + static_cast<std::size_t>(px)]);
    }
    std::printf("ride: module %.1f px, darkest rim sample %d against the background %d\n", module, lowest, static_cast<int>(kBackground));
    JAGE_CHECK(module > 6 && lowest > 240);
}

// Shake added to motion samples whose clock runs ahead of the frames' is the shake of the frame time each was taken at: the offset is found again.
JAGE_TEST(ride, shake_added_to_motion_samples_on_an_offset_clock_lands_at_their_frame_time) {
    ar::RideOptions ro = plain_ride();
    ro.frames = 300;
    ro.image_width = 64, ro.image_height = 36;
    ar::Recording r = ar::synthesize_ride(ro);
    const auto offset = [](const ar::Recording& rec) {
        std::vector<ar::PoseSample> poses;
        std::vector<ar::ImuSample> imu;
        for (const ar::RecordedFrame& f : rec.frames) {
            poses.push_back({f.frame.timestamp_ns, f.frame.sensor.physical.rotation, f.frame.tracking == ar::TrackingState::Tracking});
            imu.insert(imu.end(), f.imu.begin(), f.imu.end());
        }
        return ar::imu_time_offset(poses, imu);
    };
    for (ar::RecordedFrame& f : r.frames)
        for (ar::ImuSample& m : f.imu) m.timestamp_ns += 7300000;
    const ar::TimeOffset before = offset(r);
    ar::AddShakeOptions o;
    o.blur = false;
    o.shake.tones = {{9, {0.02f, 0.02f, 0}, 0}};
    std::string error;
    JAGE_CHECK(ar::add_shake(r, o, error) == ar::Status::Ok);
    const ar::TimeOffset after = offset(r);
    std::printf("ride: motion clock 7.3 ms ahead: found %.2f ms before the shake, %.2f ms after (correlation %.4f)\n", before.offset_ms, after.offset_ms, after.correlation);
    JAGE_CHECK(before.found && std::fabs(before.offset_ms - 7.3) < 1.0);
    JAGE_CHECK(after.found && std::fabs(after.offset_ms - 7.3) < 1.0 && after.correlation > 0.9);
}

// The rotation track of a gyroscope keeps its vibration and loses the ride's slow turn.
JAGE_TEST(ride, a_gyroscope_track_keeps_the_vibration_and_drops_the_slow_turn) {
    std::vector<ar::ImuSample> g;
    for (int i = 0; i < 2000; ++i) {
        const double t = i / 200.0;
        // a 0.2 rad/s turn about the device's y plus a 9 Hz shake of 0.004 rad about its x
        const double shake = 0.004 * 2 * 3.14159265358979323846 * 9 * std::cos(2 * 3.14159265358979323846 * 9 * t);
        g.push_back({ar::ImuKind::Gyroscope, 5000000LL * i, {static_cast<float>(shake), 0.2f, 0}});
    }
    const ar::Shake s = ar::shake_from_gyro(g);
    JAGE_CHECK(s.track.size() == 2000 && s.tones.empty());
    double peak = 0, drift = 0;
    for (int i = 200; i < 1800; ++i) {
        const ar::Quat q = ar::shake_rotation(s, i / 200.0);
        peak = std::max(peak, 2.0 * std::fabs(static_cast<double>(q.y)));  // the device's x is the sensor's y
        drift = std::max(drift, 2.0 * std::fabs(static_cast<double>(q.x)));
    }
    std::printf("ride: gyroscope track peak %.5f rad, slow turn left %.5f rad\n", peak, drift);
    JAGE_CHECK(std::fabs(peak - 0.004) < 0.0008 && drift < 0.002);
}
