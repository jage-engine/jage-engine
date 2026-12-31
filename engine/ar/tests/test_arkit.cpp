// ARKit translation, state machine, exposure-cap API, and BackendKind::ArKit host tests (manual 40).
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "arkit_state.hpp"
#include "arkit_translate.hpp"
#include "jage/ar/ar.hpp"
#include "jage/ar/backend.hpp"
#include "jage/ar/recording.hpp"
#include "jage/ar/report.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/window.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace ar = jage::ar;
namespace ak = jage::ar::arkit;

namespace {

bool near(float a, float b, float eps = 1e-5f) { return std::fabs(a - b) <= eps; }
bool near_vec(ar::Vec3 a, ar::Vec3 b, float eps = 1e-5f) { return near(a.x, b.x, eps) && near(a.y, b.y, eps) && near(a.z, b.z, eps); }
bool near_quat(ar::Quat a, ar::Quat b, float eps = 1e-5f) {
    const float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    const float s = d < 0.0f ? -1.0f : 1.0f;
    return near(a.x, s * b.x, eps) && near(a.y, s * b.y, eps) && near(a.z, s * b.z, eps) && near(a.w, s * b.w, eps);
}

// Mirrors ARFrame.displayTransformForViewRotationAngle:viewportSize: (image UV -> normalized viewport).
ak::Affine2D arkit_display_transform(std::uint32_t rotation, std::uint32_t view_w, std::uint32_t view_h, std::uint32_t img_w, std::uint32_t img_h) {
    ar::Vec2 uv[4];
    ar::background_uvs(rotation, view_w, view_h, img_w, img_h, ar::Facing::Back, uv);
    // uv(s, t) = uv[0] + (uv[1]-uv[0])*s + (uv[2]-uv[0])*t; invert that affine map to get image->viewport.
    const double ia = static_cast<double>(uv[1].x - uv[0].x);
    const double ib = static_cast<double>(uv[1].y - uv[0].y);
    const double ic = static_cast<double>(uv[2].x - uv[0].x);
    const double id = static_cast<double>(uv[2].y - uv[0].y);
    const double itx = static_cast<double>(uv[0].x);
    const double ity = static_cast<double>(uv[0].y);
    const double det = ia * id - ib * ic;
    const double a = id / det;
    const double b = -ib / det;
    const double c = -ic / det;
    const double d = ia / det;
    const double tx = (ic * ity - id * itx) / det;
    const double ty = (ib * itx - ia * ity) / det;
    return {a, b, c, d, tx, ty};
}

// Mirrors ARCamera.projectionMatrixForViewRotationAngle:viewportSize:zNear:zFar: (column-major OpenGL).
std::array<float, 16> arkit_gl_projection(const ar::Intrinsics& k, std::uint32_t rotation, std::uint32_t view_w, std::uint32_t view_h, float zn, float zf) {
    const bool across = (rotation & 1u) == 0u;  // Portrait / PortraitUpsideDown swap sensor axes
    const double iw = static_cast<double>(k.width), ih = static_cast<double>(k.height);
    const double rot_w = across ? ih : iw;
    const double rot_h = across ? iw : ih;
    const double vw = static_cast<double>(view_w), vh = static_cast<double>(view_h);
    const double scale = std::max(vw / rot_w, vh / rot_h);
    const double vis_w = vw / scale;
    const double vis_h = vh / scale;
    const double kfx = static_cast<double>(k.fx), kfy = static_cast<double>(k.fy);
    const double kcx = static_cast<double>(k.cx), kcy = static_cast<double>(k.cy);
    double fx = 0, fy = 0, cx = 0, cy = 0;
    switch (rotation & 3u) {
    case 1:  // LandscapeRight (0 deg)
        fx = kfx; fy = kfy; cx = kcx; cy = kcy; break;
    case 0:  // Portrait (90 deg)
        fx = kfy; fy = kfx; cx = ih - kcy; cy = kcx; break;
    case 3:  // LandscapeLeft (180 deg)
        fx = kfx; fy = kfy; cx = iw - kcx; cy = ih - kcy; break;
    case 2:  // PortraitUpsideDown (270 deg)
        fx = kfy; fy = kfx; cx = kcy; cy = iw - kcx; break;
    }
    const double sx = 2.0 * fx / vis_w;
    const double sy = 2.0 * fy / vis_h;
    const double ox = (rot_w - 2.0 * cx) / vis_w;
    const double oy = (2.0 * cy - rot_h) / vis_h;
    std::array<float, 16> m{};
    m[0] = static_cast<float>(sx);
    m[5] = static_cast<float>(sy);
    m[8] = static_cast<float>(ox);
    m[9] = static_cast<float>(oy);
    m[10] = -(zf + zn) / (zf - zn);
    m[11] = -1.0f;
    m[14] = -2.0f * zf * zn / (zf - zn);
    return m;
}

// Reproduces render.cpp's light_scale formula to verify r5 SHOULD 1 alignment.
std::array<float, 3> eval_light_scale(const ar::LightEstimate& l) {
    const double intensity = jage::core::detmath::pow(std::max(0.0, static_cast<double>(l.intensity)), 2.2) / 0.18;
    const float c[3] = {l.correction.x, l.correction.y, l.correction.z};
    std::array<float, 3> out{};
    for (std::size_t i = 0; i < 3; ++i)
        out[i] = static_cast<float>(jage::core::detmath::pow(std::max(0.0, static_cast<double>(c[i])), 2.2) * intensity);
    return out;
}

int g_fake_opens = 0;
std::int64_t g_fake_last_cap = -1;
bool g_fake_reject_exposure = false;

// Lightweight fake backend exercising BackendKind::ArKit registration, live exposure edits, and Frame::index / display refresh.
class FakeArKitBackend final : public ar::Backend {
public:
    std::string_view name() const noexcept override { return "arkit"; }
    ar::Status configure(const ar::SessionConfig& cfg) override {
        ++g_fake_opens;
        state_.on_configure(cfg);
        g_fake_last_cap = cfg.max_exposure_ns;
        return ar::Status::Ok;
    }
    std::vector<ar::CameraConfig> camera_configs() const override { return {{1920, 1080, 1920, 1080, 30, 30, ar::Facing::Back, false}}; }
    ar::Status set_camera(const ar::CameraConfig&) override { state_.on_set_camera(); return ar::Status::Ok; }
    ar::Status set_max_exposure_ns(std::int64_t ns) override {
        if (g_fake_reject_exposure && ns > 0) return ar::Status::Unsupported;
        state_.on_set_max_exposure(ns);
        g_fake_last_cap = state_.requested_max_exposure_ns();
        return ar::Status::Ok;
    }
    ar::CameraExposure camera_exposure() const override { return state_.camera_exposure(); }
    ar::Status resume() override { (void)state_.on_resume(false); return ar::Status::Ok; }
    ar::Status pause() override { (void)state_.on_pause(); return ar::Status::Ok; }
    void set_display(std::uint32_t r, std::uint32_t w, std::uint32_t h) override {
        rot_ = r & 3u;
        vw_ = w;
        vh_ = h;
    }
    std::uint32_t display_rotation() const noexcept override { return rot_; }
    ar::Status update(std::int64_t clock_ns, ar::Frame& frame) override {
        frame.new_image = false;
        const bool display_changed = state_.note_display(rot_, vw_, vh_);
        const bool deliver = clock_ns >= next_frame_ns_;
        if (deliver) {
            next_frame_ns_ = clock_ns + 33333333LL;
            const std::uint64_t tok = ++token_;
            (void)state_.push_mailbox({tok, clock_ns, true, false});
            std::uint64_t rel = 0;
            ak::FrameToken active{};
            if (state_.promote_mailbox(rel, active)) {
                frame.new_image = true;
                frame.timestamp_ns = clock_ns;
                frame.tracking = ar::TrackingState::Tracking;
                frame.failure = ar::TrackingFailure::None;
                frame.intrinsics = {1400.0f, 1400.0f, 960.0f, 540.0f, 1920, 1080};
                frame.texture_intrinsics = frame.intrinsics;
                state_.cache_sensor(sensor_pose_, true, 0.004);
                frame.sensor = {};
            }
        }
        if (frame.new_image || (display_changed && state_.has_active_frame())) {
            frame.view_width = vw_;
            frame.view_height = vh_;
            frame.camera = ak::display_camera_pose(sensor_pose_, rot_);
            frame.background.valid = true;
            frame.background.width = 1920;
            frame.background.height = 1080;
            ar::background_uvs(rot_, vw_, vh_, 1920, 1080, ar::Facing::Back, frame.background.uv);
            const auto gl = arkit_gl_projection(frame.texture_intrinsics, rot_, vw_, vh_, 0.05f, 100.0f);
            frame.lens = ar::lens_from_gl(gl);
        }
        return ar::Status::Ok;
    }
    void set_sensor_reads(bool on) override { state_.set_sensor_reads(on); }
    void read_sensor(ar::Frame& frame) override { state_.read_sensor(frame); }
    void read_sensor_pose(ar::Frame& frame) override { state_.read_sensor_pose(frame); }
    ar::Status camera_image(ar::ImageView&) const override { return ar::Status::NotFound; }
    ar::Status camera_texture(ar::PlatformImage&) const override { return ar::Status::NotFound; }
    std::span<const ar::Plane> planes() const noexcept override { return {}; }
    std::span<const ar::FeaturePoint> points() const noexcept override { return {}; }
    ar::Status hit_test(const ar::Frame&, ar::Vec2, std::vector<ar::Hit>& out) const override { out.clear(); return ar::Status::Ok; }
    ar::Status create_anchor(const ar::Pose&, std::uint64_t, std::uint64_t&) override { return ar::Status::Unsupported; }
    ar::Status anchor(std::uint64_t, ar::AnchorInfo&) const override { return ar::Status::NotFound; }
    ar::Status remove_anchor(std::uint64_t) override { return ar::Status::NotFound; }
    std::vector<ar::AnchorInfo> anchors() const override { return {}; }
    ar::Status start_video(std::string_view) override { return ar::Status::Unsupported; }
    ar::Status stop_video() override { return ar::Status::Unsupported; }
    ar::BufferStats buffer_stats() const override { return state_.buffer_stats(); }

private:
    ak::ArKitState state_;
    ar::Pose sensor_pose_{{1.0f, 2.0f, 3.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
    std::uint32_t rot_ = 1, vw_ = 1920, vh_ = 1080;
    std::int64_t next_frame_ns_ = 0;
    std::uint64_t token_ = 0;
};

std::unique_ptr<ar::Backend> make_fake_arkit() { return std::make_unique<FakeArKitBackend>(); }

}  // namespace

// Acceptance: pose/matrix round-trip, display rotation 0/90/180/270 deg, ScreenOrientation mapping, and active_display fallback.
JAGE_TEST(arkit, coordinate_conversion_and_display_orientation) {
    const ar::Pose sensor{{1.25f, -0.5f, 3.75f}, {0.0f, 0.38268343f, 0.0f, 0.92387953f}};
    const std::array<float, 16> m = ak::matrix_from_pose(sensor);
    const ar::Pose back = ak::pose_from_matrix(m);
    JAGE_CHECK(near_vec(back.position, sensor.position, 1e-6f));
    JAGE_CHECK(near_quat(back.rotation, sensor.rotation, 1e-6f));

    // Display rotations: LandscapeRight(1)->0 deg, Portrait(0)->90 deg, LandscapeLeft(3)->180 deg, PortraitUpsideDown(2)->270 deg.
    const ar::Pose id_sensor{{0.5f, 1.5f, -2.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
    const ar::Pose p_lr = ak::display_camera_pose(id_sensor, 1);
    const ar::Pose p_port = ak::display_camera_pose(id_sensor, 0);
    const ar::Pose p_ll = ak::display_camera_pose(id_sensor, 3);
    const ar::Pose p_pud = ak::display_camera_pose(id_sensor, 2);
    JAGE_CHECK(near_vec(ar::rotate(p_lr.rotation, {1, 0, 0}), {1, 0, 0}, 1e-6f));
    JAGE_CHECK(near_vec(ar::rotate(p_port.rotation, {1, 0, 0}), {0, 1, 0}, 1e-6f));
    JAGE_CHECK(near_vec(ar::rotate(p_port.rotation, {0, 1, 0}), {-1, 0, 0}, 1e-6f));
    JAGE_CHECK(near_vec(ar::rotate(p_ll.rotation, {1, 0, 0}), {-1, 0, 0}, 1e-6f));
    JAGE_CHECK(near_vec(ar::rotate(p_ll.rotation, {0, 1, 0}), {0, -1, 0}, 1e-6f));
    JAGE_CHECK(near_vec(ar::rotate(p_pud.rotation, {1, 0, 0}), {0, -1, 0}, 1e-6f));
    JAGE_CHECK(near_vec(ar::rotate(p_pud.rotation, {0, 1, 0}), {1, 0, 0}, 1e-6f));

    std::uint32_t rot = 99;
    JAGE_CHECK(ak::rotation_from_screen_orientation(jage::platform::ScreenOrientation::Portrait, rot) && rot == 0 && ak::view_rotation_angle(rot) == 90);
    JAGE_CHECK(ak::rotation_from_screen_orientation(jage::platform::ScreenOrientation::LandscapeRight, rot) && rot == 1 && ak::view_rotation_angle(rot) == 0);
    JAGE_CHECK(ak::rotation_from_screen_orientation(jage::platform::ScreenOrientation::PortraitUpsideDown, rot) && rot == 2 && ak::view_rotation_angle(rot) == 270);
    JAGE_CHECK(ak::rotation_from_screen_orientation(jage::platform::ScreenOrientation::LandscapeLeft, rot) && rot == 3 && ak::view_rotation_angle(rot) == 180);
    JAGE_CHECK(!ak::rotation_from_screen_orientation(jage::platform::ScreenOrientation::Unknown, rot));

    const ak::DisplaySelection ok_disp = ak::resolve_display(true, jage::platform::ScreenOrientation::Portrait, 1179, 2556, 1920, 1080);
    JAGE_CHECK(ok_disp.rotation == 0 && ok_disp.width == 1179 && ok_disp.height == 2556);
    const ak::DisplaySelection fb_disp = ak::resolve_display(false, jage::platform::ScreenOrientation::Unknown, 0, 0, 1920, 1080);
    JAGE_CHECK(fb_disp.rotation == 1 && fb_disp.width == 1920 && fb_disp.height == 1080);
}

// Acceptance: independent lens_from_gl vs inverted displayTransform UVs agree <= 1e-5 across all 4 orientations and 3 aspect ratios, and mismatch produces non-zero reprojection error.
JAGE_TEST(arkit, independent_projection_matches_display_transform_and_catches_mismatch) {
    const ar::Intrinsics k{1420.5f, 1418.25f, 948.0f, 552.0f, 1920, 1080};
    struct ViewCase { std::uint32_t w, h; };
    const ViewCase aspects[3] = {{2556, 1179}, {1920, 1080}, {1600, 1200}};  // 19.5:9, 16:9, 4:3
    for (const ViewCase& a : aspects) {
        for (std::uint32_t rot = 0; rot < 4; ++rot) {
            const bool port = (rot & 1u) == 0u;
            const std::uint32_t vw = port ? a.h : a.w;
            const std::uint32_t vh = port ? a.w : a.h;
            const ak::Affine2D dt = arkit_display_transform(rot, vw, vh, k.width, k.height);
            ar::Vec2 uv[4];
            JAGE_CHECK(ak::display_transform_to_uvs(dt, uv));
            ar::Lens from_uv{};
            JAGE_CHECK(ar::lens_from_corners(k, uv, from_uv));
            const auto gl = arkit_gl_projection(k, rot, vw, vh, 0.05f, 100.0f);
            const ar::Lens from_gl = ar::lens_from_gl(gl);
            JAGE_CHECK(near(from_gl.scale_x, from_uv.scale_x, 1e-5f));
            JAGE_CHECK(near(from_gl.scale_y, from_uv.scale_y, 1e-5f));
            JAGE_CHECK(near(from_gl.offset_x, from_uv.offset_x, 1e-5f));
            JAGE_CHECK(near(from_gl.offset_y, from_uv.offset_y, 1e-5f));

            ar::Frame f;
            f.tracking = ar::TrackingState::Tracking;
            f.view_width = vw;
            f.view_height = vh;
            f.camera = ak::display_camera_pose({{0, 0, 0}, {0, 0, 0, 1}}, rot);
            f.lens = from_gl;
            f.texture_intrinsics = k;
            f.background.valid = true;
            f.background.width = k.width;
            f.background.height = k.height;
            for (int i = 0; i < 4; ++i) f.background.uv[i] = uv[i];
            const ar::FeaturePoint pts[2] = {{1, {0.3f, 0.2f, -2.0f}, 1.0f}, {2, {-0.4f, -0.15f, -3.0f}, 1.0f}};
            const float ok_err = ar::reprojection_error(f, pts);
            JAGE_CHECK(!std::isnan(ok_err) && ok_err < 1e-3f);

            // Deliberate orientation mismatch proves the check is non-tautological.
            const auto bad_gl = arkit_gl_projection(k, (rot + 1u) & 3u, vw, vh, 0.05f, 100.0f);
            f.lens = ar::lens_from_gl(bad_gl);
            const float bad_err = ar::reprojection_error(f, pts);
            JAGE_CHECK(!std::isnan(bad_err) && bad_err > 10.0f);
        }
    }
    ar::Vec2 singular[4];
    JAGE_CHECK(!ak::display_transform_to_uvs({0, 0, 0, 0, 0, 0}, singular));
}

// Acceptance: tracking table, thermal, light estimate (r5 SHOULD 1), IMU accel, point ID fold, UBSan-safe timestamps, plane ceiling flip & polygon, hit basis, focus.
JAGE_TEST(arkit, tracking_thermal_light_imu_planes_hits_and_focus) {
    // Tracking table (all 7 rows + interrupted override)
    struct TrackRow { ak::ArKitTrackingState s; ak::ArKitTrackingReason r; bool intr; ar::TrackingState ws; ar::TrackingFailure wf; };
    const TrackRow rows[] = {
        {ak::ArKitTrackingState::Normal, ak::ArKitTrackingReason::None, false, ar::TrackingState::Tracking, ar::TrackingFailure::None},
        {ak::ArKitTrackingState::NotAvailable, ak::ArKitTrackingReason::None, false, ar::TrackingState::Stopped, ar::TrackingFailure::BadState},
        {ak::ArKitTrackingState::NotAvailable, ak::ArKitTrackingReason::None, true, ar::TrackingState::Paused, ar::TrackingFailure::CameraUnavailable},
        {ak::ArKitTrackingState::Limited, ak::ArKitTrackingReason::Initializing, false, ar::TrackingState::Paused, ar::TrackingFailure::None},
        {ak::ArKitTrackingState::Limited, ak::ArKitTrackingReason::ExcessiveMotion, false, ar::TrackingState::Paused, ar::TrackingFailure::ExcessiveMotion},
        {ak::ArKitTrackingState::Limited, ak::ArKitTrackingReason::InsufficientFeatures, false, ar::TrackingState::Paused, ar::TrackingFailure::InsufficientFeatures},
        {ak::ArKitTrackingState::Limited, ak::ArKitTrackingReason::Relocalizing, false, ar::TrackingState::Paused, ar::TrackingFailure::BadState},
        {ak::ArKitTrackingState::Limited, ak::ArKitTrackingReason::None, false, ar::TrackingState::Paused, ar::TrackingFailure::None},
    };
    for (const TrackRow& row : rows) {
        ar::TrackingState ts{};
        ar::TrackingFailure tf{};
        ak::translate_tracking(row.s, row.r, row.intr, ts, tf);
        JAGE_CHECK(ts == row.ws && tf == row.wf);
    }

    // Thermal mapping + NaN headroom
    JAGE_CHECK(ak::thermal_from_platform(jage::core::ThermalState::Nominal).status == ar::ThermalStatus::None);
    JAGE_CHECK(ak::thermal_from_platform(jage::core::ThermalState::Light).status == ar::ThermalStatus::Light);
    JAGE_CHECK(ak::thermal_from_platform(jage::core::ThermalState::Severe).status == ar::ThermalStatus::Severe);
    JAGE_CHECK(ak::thermal_from_platform(jage::core::ThermalState::Critical).status == ar::ThermalStatus::Critical);
    JAGE_CHECK(std::isnan(ak::thermal_from_platform(jage::core::ThermalState::Nominal).headroom));

    // Light estimate (r5 SHOULD 1: 1000 lm + 6500 K -> light_scale == {1, 1, 1} within 1e-3, linear lumen ratio)
    const ar::LightEstimate neutral = ak::light_estimate_from(true, 1000.0, 6500.0);
    JAGE_CHECK(neutral.valid && near(neutral.correction.y, 1.0f, 1e-6f));
    const auto ns = eval_light_scale(neutral);
    JAGE_CHECK(near(ns[0], 1.0f, 1e-3f) && near(ns[1], 1.0f, 1e-3f) && near(ns[2], 1.0f, 1e-3f));
    const auto half_s = eval_light_scale(ak::light_estimate_from(true, 500.0, 6500.0));
    JAGE_CHECK(near(half_s[0], 0.5f, 1e-3f) && near(half_s[1], 0.5f, 1e-3f) && near(half_s[2], 0.5f, 1e-3f));
    const ar::LightEstimate warm = ak::light_estimate_from(true, 1000.0, 3000.0);
    JAGE_CHECK(warm.valid && warm.correction.x > warm.correction.z && near(warm.correction.y, 1.0f, 1e-6f));
    JAGE_CHECK(!ak::light_estimate_from(false, 1000.0, 6500.0).valid);

    // IMU accel conversion, 64-to-32 point ID folding, and UBSan-safe timestamps
    const ar::Vec3 acc = ak::accel_from_cm(0.0, -1.0, 0.0);
    JAGE_CHECK(near_vec(acc, {0.0f, 9.80665f, 0.0f}, 1e-4f));
    JAGE_CHECK(ak::fold_point_id(0x123456789ABCDEF0ULL) == (0x12345678u ^ 0x9ABCDEF0u));
    JAGE_CHECK(ak::saturate_seconds_to_ns(std::numeric_limits<double>::quiet_NaN()) == 0);
    JAGE_CHECK(ak::saturate_seconds_to_ns(1e30) == std::numeric_limits<std::int64_t>::max());
    std::int64_t exp_ns = -1;
    JAGE_CHECK(ak::translate_exposure_ns(0.004, exp_ns) && exp_ns == 4000000);
    JAGE_CHECK(!ak::translate_exposure_ns(-0.001, exp_ns) && exp_ns == 0);
    JAGE_CHECK(!ak::translate_exposure_ns(std::numeric_limits<double>::quiet_NaN(), exp_ns) && exp_ns == 0);
    JAGE_CHECK(ak::translate_exposure_ns(1e20, exp_ns) && exp_ns == ar::kMaxTimestampNs);

    // Plane translation: floor + ceiling (180-deg X flip -> outward normal (0,-1,0)) + polygon verified by cast_hits
    const ar::Vec3 quad[4] = {{-1.0f, 0.0f, -1.0f}, {1.0f, 0.0f, -1.0f}, {1.0f, 0.0f, 1.0f}, {-1.0f, 0.0f, 1.0f}};
    ak::RawPlane floor_raw;
    floor_raw.id = 10;
    floor_raw.alignment = ak::ArKitPlaneAlignment::Horizontal;
    floor_raw.classification = ak::ArKitPlaneClassification::Floor;
    floor_raw.transform = ak::matrix_from_pose({{0.0f, 0.0f, -3.0f}, {0.0f, 0.0f, 0.0f, 1.0f}});
    floor_raw.extent_width = 2.0f;
    floor_raw.extent_height = 2.0f;
    floor_raw.rotation_y = 0.5f;
    floor_raw.boundary_vertices = quad;
    const ar::Plane floor_plane = ak::translate_plane(floor_raw);
    JAGE_CHECK(floor_plane.type == ar::PlaneType::HorizontalUp && near(floor_plane.extent_x, 2.0f) && near(floor_plane.extent_z, 2.0f));
    JAGE_CHECK(near_vec(ar::rotate(floor_plane.center.rotation, {0, 1, 0}), {0, 1, 0}, 1e-5f));
    JAGE_CHECK(floor_plane.polygon.size() == 4 && ar::inside_polygon(floor_plane.polygon, 0.0f, 0.0f));

    ak::RawPlane ceil_raw = floor_raw;
    ceil_raw.id = 11;
    ceil_raw.classification = ak::ArKitPlaneClassification::Ceiling;
    ceil_raw.transform = ak::matrix_from_pose({{0.0f, 2.5f, -3.0f}, {0.0f, 0.0f, 0.0f, 1.0f}});
    const ar::Plane ceiling = ak::translate_plane(ceil_raw);
    JAGE_CHECK(ceiling.type == ar::PlaneType::HorizontalDown);
    JAGE_CHECK(near_vec(ar::rotate(ceiling.center.rotation, {0, 1, 0}), {0, -1, 0}, 1e-5f));
    JAGE_CHECK(ar::inside_polygon(ceiling.polygon, 0.0f, 0.0f));

    // Upward ray hits ceiling (downward normal), downward ray hits floor_plane (upward normal) via cast_hits.
    ar::Frame hit_frame;
    hit_frame.tracking = ar::TrackingState::Tracking;
    hit_frame.view_width = 100;
    hit_frame.view_height = 100;
    hit_frame.lens = {1.0f, 1.0f, 0.0f, 0.0f};
    hit_frame.camera = {{0.0f, 1.25f, -3.0f}, ar::from_axes({1, 0, 0}, {0, 0, 1}, {0, -1, 0})};  // looking straight UP (+Y = -Z_cam)
    const ar::Plane both[2] = {floor_plane, ceiling};
    std::vector<ar::Hit> up_hits;
    ar::cast_hits(hit_frame, both, {}, {50.0f, 50.0f}, up_hits);
    JAGE_CHECK(up_hits.size() == 1 && up_hits[0].trackable == 11 && near(up_hits[0].distance, 1.25f, 1e-4f));
    hit_frame.camera = {{0.0f, 1.25f, -3.0f}, ar::from_axes({1, 0, 0}, {0, 0, -1}, {0, 1, 0})};  // looking straight DOWN (-Y = -Z_cam)
    std::vector<ar::Hit> down_hits;
    ar::cast_hits(hit_frame, both, {}, {50.0f, 50.0f}, down_hits);
    JAGE_CHECK(down_hits.size() == 1 && down_hits[0].trackable == 10 && near(down_hits[0].distance, 1.25f, 1e-4f));

    // Hit-test translation (plane & point) + focus_from_av
    ak::RawHit rh;
    rh.world_transform = ak::matrix_from_pose({{0.0f, 0.0f, -2.0f}, {0.0f, 0.0f, 0.0f, 1.0f}});
    rh.is_plane = true;
    rh.trackable = 42;
    const ar::Hit h_plane = ak::translate_hit(rh, {0, 1, 0}, {0, -0.4472136f, -0.8944272f}, {0, 0, 0, 1});
    JAGE_CHECK(h_plane.kind == ar::HitKind::Plane && h_plane.trackable == 42 && near(h_plane.distance, std::sqrt(5.0f), 1e-4f));
    JAGE_CHECK(near_vec(ar::rotate(h_plane.pose.rotation, {0, 1, 0}), {0, 1, 0}, 1e-5f));
    rh.is_plane = false;
    const ar::Hit h_pt = ak::translate_hit(rh, {0, 1, 0}, {0, -0.4472136f, -0.8944272f}, {0, 0, 0, 1});
    JAGE_CHECK(h_pt.kind == ar::HitKind::Point && h_pt.trackable == 0);

    JAGE_CHECK(ak::focus_from_av(true, ak::ArKitFocusMode::Locked, ar::FocusMode::Auto).autofocus == 0);
    JAGE_CHECK(ak::focus_from_av(true, ak::ArKitFocusMode::AutoFocus, ar::FocusMode::Fixed).autofocus == 1);
    JAGE_CHECK(ak::focus_from_av(true, ak::ArKitFocusMode::ContinuousAutoFocus, ar::FocusMode::Fixed).autofocus == 3);
    JAGE_CHECK(ak::focus_from_av(false, ak::ArKitFocusMode::Locked, ar::FocusMode::Auto).autofocus == 3);
    JAGE_CHECK(ak::focus_from_av(false, ak::ArKitFocusMode::ContinuousAutoFocus, ar::FocusMode::Fixed).autofocus == 0);
}

// Acceptance: ArKitState mailbox, BufferStats, exposure-cap state machine, startup-while-suspended, relocalization int64 timer, and sensor_reads_ gating.
JAGE_TEST(arkit, state_machine_mailbox_exposure_relocalize_and_sensor_gating) {
    // Exposure clamping
    JAGE_CHECK(ak::clamp_exposure_ns(0, 100000, 33000000) == 0);
    JAGE_CHECK(ak::clamp_exposure_ns(-5, 100000, 33000000) == 0);
    JAGE_CHECK(ak::clamp_exposure_ns(50000, 100000, 33000000) == 100000);
    JAGE_CHECK(ak::clamp_exposure_ns(4000000, 100000, 33000000) == 4000000);
    JAGE_CHECK(ak::clamp_exposure_ns(50000000, 100000, 33000000) == 33000000);

    ak::ArKitState st;
    // Permission Pending retry: requests prompt once, then Pending without re-prompting, then Authorized -> Ok
    std::atomic<bool> perm_gate{false};
    bool prompt = false;
    JAGE_CHECK(ak::check_permission_gated(ak::PermissionState::NotDetermined, perm_gate, prompt) == ar::Status::Pending && prompt);
    JAGE_CHECK(ak::check_permission_gated(ak::PermissionState::NotDetermined, perm_gate, prompt) == ar::Status::Pending && !prompt);
    JAGE_CHECK(ak::check_permission_gated(ak::PermissionState::Denied, perm_gate, prompt) == ar::Status::Unsupported && !prompt);
    JAGE_CHECK(ak::check_permission_gated(ak::PermissionState::Authorized, perm_gate, prompt) == ar::Status::Ok && !prompt);

    ar::SessionConfig cfg;
    cfg.max_exposure_ns = 4000000;
    st.on_configure(cfg);

    // Startup resume() while application_suspended() == true holds start until on_suspend(false).
    JAGE_CHECK(st.on_resume(true) == ak::RunAction::None && st.resume_on_foreground() && !st.camera_on());
    JAGE_CHECK(st.on_suspend(false) == ak::RunAction::Run && st.camera_on() && !st.resume_on_foreground());
    JAGE_CHECK(st.on_suspend(true) == ak::RunAction::Pause && !st.camera_on() && st.resume_on_foreground());
    JAGE_CHECK(st.on_suspend(false) == ak::RunAction::Run && st.camera_on() && st.exposure_dirty());

    // Exposure cap apply/verify on activeFormat change, drift, focus change, interruption, and nil device
    auto dec = st.evaluate_exposure_cap(true, 100, 0, 100000, 33000000);
    JAGE_CHECK(dec.should_apply && dec.target_ns == 4000000);
    st.note_exposure_applied(100, 4000000, 100000, 33000000);
    JAGE_CHECK(!st.evaluate_exposure_cap(true, 100, 4000000, 100000, 33000000).should_apply);
    JAGE_CHECK(st.evaluate_exposure_cap(true, 101, 4000000, 100000, 33000000).should_apply);  // format changed
    JAGE_CHECK(st.evaluate_exposure_cap(true, 100, 8000000, 100000, 33000000).should_apply);  // live duration drifted
    JAGE_CHECK(st.on_set_focus(ar::FocusMode::Fixed) && st.exposure_dirty());
    st.note_exposure_applied(100, 4000000, 100000, 33000000);
    st.on_interruption_began();
    JAGE_CHECK(st.interrupted() && st.camera_on());  // never calls pause inside interruption
    JAGE_CHECK(st.reconcile_update(false) == ak::RunAction::None && st.interrupted());
    // Suspend while interrupted clears interrupted_ across Pause/Run without needing on_interruption_ended.
    JAGE_CHECK(st.on_suspend(true) == ak::RunAction::Pause && !st.interrupted() && !st.camera_on());
    JAGE_CHECK(st.on_suspend(false) == ak::RunAction::Run && !st.interrupted() && st.camera_on());
    st.on_interruption_began();
    JAGE_CHECK(st.on_pause() == ak::RunAction::Pause && !st.interrupted() && !st.camera_on());
    JAGE_CHECK(st.on_resume(false) == ak::RunAction::Run && !st.interrupted() && st.camera_on());
    st.on_interruption_began();
    JAGE_CHECK(st.interrupted() && st.camera_on());
    st.on_interruption_ended();
    JAGE_CHECK(!st.interrupted() && st.exposure_dirty());

    // Integer-ns 5 s relocalization timeout triggers reset and dirties exposure
    st.note_exposure_applied(100, 4000000, 100000, 33000000);
    JAGE_CHECK(!st.step_relocalization(true, 1000000000LL));
    JAGE_CHECK(!st.step_relocalization(true, 5999999999LL));
    JAGE_CHECK(st.step_relocalization(true, 6000000000LL) && st.exposure_dirty());

    // Nil device reports cap_supported == false
    ak::ArKitState nil_st;
    nil_st.on_configure(cfg);
    JAGE_CHECK(!nil_st.evaluate_exposure_cap(false, 0, 0, 0, 0).should_apply && !nil_st.camera_exposure().cap_supported);

    // Single-slot mailbox swap + BufferStats accounting (held == 0 && acquired == released at close)
    JAGE_CHECK(st.push_mailbox({1, 100, true, false}) == 0);
    JAGE_CHECK(st.push_mailbox({2, 200, true, false}) == 1);  // unconsumed token 1 replaced
    std::uint64_t rel_active = 0, rel_mail = 0;
    ak::FrameToken active{};
    JAGE_CHECK(st.promote_mailbox(rel_active, active) && rel_active == 0 && active.token == 2);
    JAGE_CHECK(st.buffer_stats().acquired == 1 && st.buffer_stats().held == 1 && st.buffer_stats().released == 0);
    JAGE_CHECK(st.push_mailbox({3, 200, true, false}) == 0);  // duplicate timestamp ignored and cleared
    JAGE_CHECK(!st.promote_mailbox(rel_active, active));
    JAGE_CHECK(st.push_mailbox({4, 300, true, false}) == 0);
    JAGE_CHECK(st.promote_mailbox(rel_active, active) && rel_active == 2 && active.token == 4);
    JAGE_CHECK(st.buffer_stats().acquired == 2 && st.buffer_stats().held == 1 && st.buffer_stats().released == 1);
    st.release_all_frames(rel_active, rel_mail);
    JAGE_CHECK(rel_active == 4 && st.buffer_stats().held == 0 && st.buffer_stats().acquired == st.buffer_stats().released && st.epoch() == 1);

    // Sensor caching & sensor_reads_ gating
    ar::Frame f;
    st.set_sensor_reads(false);
    st.cache_sensor({{1, 2, 3}, {0, 0, 0, 1}}, true, 0.004);
    JAGE_CHECK(st.camera_exposure().last_exposure_ns == 4000000);
    st.read_sensor(f);
    JAGE_CHECK(f.sensor.present == 0);
    st.set_sensor_reads(true);
    st.read_sensor_pose(f);
    JAGE_CHECK(f.sensor.present == ar::kSensorPose && f.sensor.exposure_ns == 0 && near_vec(f.sensor.physical.position, {1, 2, 3}));
    st.read_sensor(f);
    JAGE_CHECK(f.sensor.present == (ar::kSensorPose | ar::kSensorExposure) && f.sensor.exposure_ns == 4000000 && near_vec(f.sensor.physical.position, {1, 2, 3}));
    st.cache_sensor({{9, 9, 9}, {0, 0, 0, 1}}, false, -1.0);
    st.read_sensor(f);
    JAGE_CHECK(f.sensor.present == 0 && f.sensor.physical == ar::Pose{} && f.sensor.exposure_ns == 0);
}

// Acceptance: BackendKind::ArKit registration/fallback, Frame::index + display refresh at 2x tick rate, live ArSession::max_exposure_ms without reopen, NullBackend exposure.
JAGE_TEST(arkit, backend_registration_live_exposure_edit_and_null_exposure) {
    JAGE_CHECK(ar::backend_name(ar::BackendKind::ArKit) == "arkit");
    JAGE_CHECK(!ar::backend_available(ar::BackendKind::ArKit));

    g_fake_opens = 0;
    g_fake_last_cap = -1;
    ar::register_backend(ar::BackendKind::ArKit, &make_fake_arkit);
    JAGE_CHECK(ar::backend_available(ar::BackendKind::ArKit));

    // Auto picks ArKit when registered and ArCore is not.
    ar::Session s;
    ar::SessionConfig cfg;
    cfg.backend = ar::BackendKind::Auto;
    cfg.max_exposure_ns = 4000000;
    JAGE_CHECK(s.open(cfg) == ar::Status::Ok && s.backend() == ar::BackendKind::ArKit && g_fake_last_cap == 4000000);
    JAGE_CHECK(s.resume() == ar::Status::Ok);
    s.set_display(1, 1920, 1080);
    JAGE_CHECK(s.update(0) == ar::Status::Ok && s.frame().index == 1 && s.frame().new_image && s.frame().view_width == 1920 && s.frame().sensor.present == 0);
    // Mid-frame tick at 2x rate with rotation change refreshes display without bumping new_image or index.
    s.set_display(0, 1080, 1920);
    JAGE_CHECK(s.update(16666667LL) == ar::Status::Ok && s.frame().index == 1 && !s.frame().new_image && s.frame().view_width == 1080 && s.frame().view_height == 1920);
    // Next camera frame advances index by 1.
    JAGE_CHECK(s.update(33333333LL) == ar::Status::Ok && s.frame().index == 2 && s.frame().new_image);
    s.close();

    // Live ArSession::max_exposure_ms edit updates backend without reopening session.
    ar::link_ar_components();
    g_fake_opens = 0;
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity e = w.create<ar::ArSession>();
    w.get<ar::ArSession>(e)->backend = ar::BackendKind::ArKit;
    sim.run(1);
    JAGE_CHECK(g_fake_opens == 1 && g_fake_last_cap == 0);
    w.get<ar::ArSession>(e)->max_exposure_ms = 4.0f;
    sim.run(1);
    JAGE_CHECK(g_fake_opens == 1 && g_fake_last_cap == 4000000);
    ar::release(w);
    ar::register_backend(ar::BackendKind::ArKit, nullptr);
    JAGE_CHECK(!ar::backend_available(ar::BackendKind::ArKit));

    // NullBackend exposure: populates last_exposure_ns from RecordedFrame::sensor and accepts set_max_exposure_ns.
    ar::Recording rec = ar::synthesize_recording({});
    rec.frames[0].frame.sensor.present |= ar::kSensorExposure;
    rec.frames[0].frame.sensor.exposure_ns = 6500000;
    ar::Session ns;
    ar::SessionConfig ncfg;
    ncfg.backend = ar::BackendKind::Null;
    ncfg.data = std::make_shared<const ar::Recording>(rec);
    ncfg.max_exposure_ns = 4000000;
    JAGE_CHECK(ns.open(ncfg) == ar::Status::Ok && ns.resume() == ar::Status::Ok && ns.update(0) == ar::Status::Ok);
    const ar::CameraExposure ne = ns.camera_exposure();
    JAGE_CHECK(ne.cap_supported && ne.requested_max_ns == 4000000 && ne.applied_max_ns == 4000000 && ne.last_exposure_ns == 6500000);
    JAGE_CHECK(ns.set_max_exposure_ns(0) == ar::Status::Ok && ns.camera_exposure().requested_max_ns == 0 && ns.camera_exposure().applied_max_ns == 0);
    ns.close();
}

// Unsupported exposure cap at open warns and resets, world helper persists across steps, and ar info / session CLI work.
JAGE_TEST(arkit, unsupported_exposure_cap_at_open_and_cli_options) {
    g_fake_reject_exposure = true;
    ar::register_backend(ar::BackendKind::ArKit, &make_fake_arkit);
    ar::Session s;
    ar::SessionConfig cfg;
    cfg.backend = ar::BackendKind::ArKit;
    cfg.max_exposure_ns = 4000000;
    JAGE_CHECK(s.open(cfg) == ar::Status::Ok && s.config().max_exposure_ns == 0);
    s.close();

    ar::link_ar_components();
    int warnings = 0;
    jage::core::set_diagnostic_listener(
        [](const jage::core::Diagnostic& d, void* u, void*) {
            if (d.severity == jage::core::Severity::Warning && d.subsystem == "ar") ++(*static_cast<int*>(u));
        },
        &warnings, nullptr);
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity e = w.create<ar::ArSession>();
    w.get<ar::ArSession>(e)->backend = ar::BackendKind::ArKit;
    w.get<ar::ArSession>(e)->max_exposure_ms = 4.0f;
    sim.run(1);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    const ar::Session* ws = ar::session_of(w);
    JAGE_CHECK(warnings > 0 && w.get<ar::ArSession>(e)->max_exposure_ms == 0.0f && ws != nullptr && ws->config().max_exposure_ns == 0);
    JAGE_CHECK(ar::set_max_exposure_ms(w, 4.0f) == ar::Status::Unsupported && w.get<ar::ArSession>(e)->max_exposure_ms == 0.0f);
    ar::release(w);
    g_fake_reject_exposure = false;

    jage::ecs::World w2;
    jage::sim::Simulation sim2(w2, 60);
    const jage::ecs::Entity e2 = w2.create<ar::ArSession>();
    w2.get<ar::ArSession>(e2)->backend = ar::BackendKind::ArKit;
    sim2.run(1);
    JAGE_CHECK(ar::set_max_exposure_ms(w2, 4.0f) == ar::Status::Ok && w2.get<ar::ArSession>(e2)->max_exposure_ms == 4.0f);
    sim2.run(1);
    const ar::Session* ws2 = ar::session_of(w2);
    JAGE_CHECK(ws2 != nullptr && ws2->config().max_exposure_ns == 4000000 && ws2->camera_exposure().requested_max_ns == 4000000 &&
               w2.get<ar::ArSession>(e2)->max_exposure_ms == 4.0f);
    ar::release(w2);

    auto capture_ar_info = [&]() -> std::string {
        jage::test::TempDir td("ar-info");
        const std::string out_path = jage::platform::join(td.path(), "out.json");
        std::fflush(stdout);
#ifdef _WIN32
        const int saved = _dup(_fileno(stdout));
#else
        const int saved = dup(fileno(stdout));
#endif
        std::FILE* f = std::fopen(out_path.c_str(), "wb");
        if (saved < 0 || f == nullptr) {
            if (f != nullptr) std::fclose(f);
#ifdef _WIN32
            if (saved >= 0) _close(saved);
#else
            if (saved >= 0) close(saved);
#endif
            return {};
        }
#ifdef _WIN32
        (void)_dup2(_fileno(f), _fileno(stdout));
#else
        (void)dup2(fileno(f), fileno(stdout));
#endif
        const jage::core::Command* cmd = jage::core::find_command("ar");
        const std::string_view info_only[] = {"info"};
        if (cmd != nullptr) (void)jage::core::run_command(*cmd, info_only);
        std::fflush(stdout);
#ifdef _WIN32
        (void)_dup2(saved, _fileno(stdout));
        _close(saved);
#else
        (void)dup2(saved, fileno(stdout));
        close(saved);
#endif
        std::fclose(f);
        std::string text;
        (void)jage::platform::read_text(out_path, text);
        return text;
    };

    const std::string info_arkit = capture_ar_info();
    JAGE_CHECK(info_arkit.find("\"arkit\": true") != std::string::npos && info_arkit.find("\"auto\": \"arkit\"") != std::string::npos);
    ar::register_backend(ar::BackendKind::ArCore, &make_fake_arkit);
    const std::string info_both = capture_ar_info();
    JAGE_CHECK(info_both.find("\"arcore\": true") != std::string::npos && info_both.find("\"arkit\": true") != std::string::npos &&
               info_both.find("\"auto\": \"arcore\"") != std::string::npos);
    ar::register_backend(ar::BackendKind::ArCore, nullptr);
    ar::register_backend(ar::BackendKind::ArKit, nullptr);

    const std::string exe = jage::platform::executable_path();
    jage::platform::ProcessResult out;
    const std::string_view info_args[] = {"ar", "info"};
    JAGE_CHECK(jage::test::run_process(exe, info_args, out));
    JAGE_CHECK(out.stdout_text.find("\"arkit\": false") != std::string::npos && out.stdout_text.find("\"auto\": \"null\"") != std::string::npos);

    const std::string_view session_arkit[] = {"ar", "session", "--backend", "arkit", "--max-exposure-ms", "4"};
    JAGE_CHECK(jage::test::run_process(exe, session_arkit, out, 1));
    const std::string_view bad_neg[] = {"ar", "session", "--max-exposure-ms", "-1"};
    JAGE_CHECK(jage::test::run_process(exe, bad_neg, out, 2));
    const std::string_view bad_high[] = {"ar", "session", "--max-exposure-ms", "1001"};
    JAGE_CHECK(jage::test::run_process(exe, bad_high, out, 2));
}

// Session error mapping, WorldTrackingFailed reset-on-resume, and single-shot gated camera prompt across open retries.
JAGE_TEST(arkit, session_error_recovery_and_gated_permission_prompt) {
    ak::ArKitState st;
    ar::SessionConfig cfg;
    st.on_configure(cfg);
    JAGE_CHECK(st.on_resume(false) == ak::RunAction::Run && st.camera_on());

    // CameraUnauthorized and SensorUnavailable map to CameraUnavailable and stop auto-restart in reconcile_update.
    st.on_error(ak::ArKitErrorCode::CameraUnauthorized);
    JAGE_CHECK(st.failed() && !st.camera_on() && st.error_failure() == ar::TrackingFailure::CameraUnavailable && !st.reset_on_resume());
    JAGE_CHECK(st.reconcile_update(false) == ak::RunAction::None && !st.camera_on());
    JAGE_CHECK(st.on_pause() == ak::RunAction::None && !st.failed());
    JAGE_CHECK(st.on_resume(false) == ak::RunAction::Run && st.camera_on() && !st.failed());

    st.on_error(ak::ArKitErrorCode::SensorUnavailable);
    JAGE_CHECK(st.failed() && st.error_failure() == ar::TrackingFailure::CameraUnavailable && !st.reset_on_resume());
    JAGE_CHECK(st.on_resume(false) == ak::RunAction::Run && st.camera_on());

    st.on_error(ak::ArKitErrorCode::SensorFailed);
    JAGE_CHECK(st.failed() && st.error_failure() == ar::TrackingFailure::BadState && !st.reset_on_resume());
    JAGE_CHECK(st.on_resume(false) == ak::RunAction::Run && st.camera_on());

    // WorldTrackingFailed maps to BadState, holds off auto-restart, and consumes RunResetTracking after pause -> resume.
    st.on_error(ak::ArKitErrorCode::WorldTrackingFailed);
    JAGE_CHECK(st.failed() && !st.camera_on() && st.error_failure() == ar::TrackingFailure::BadState && st.reset_on_resume());
    JAGE_CHECK(st.reconcile_update(false) == ak::RunAction::None && !st.camera_on());
    JAGE_CHECK(st.on_pause() == ak::RunAction::None && !st.failed() && st.reset_on_resume());
    JAGE_CHECK(st.on_resume(false) == ak::RunAction::RunResetTracking && st.camera_on() && !st.reset_on_resume() && st.exposure_dirty());
    // Subsequent pause -> resume uses normal Run once reset_on_resume_ has been consumed.
    JAGE_CHECK(st.on_pause() == ak::RunAction::Pause && !st.camera_on());
    JAGE_CHECK(st.on_resume(false) == ak::RunAction::Run && st.camera_on());

    // WorldTrackingFailed followed by suspend -> foreground also consumes RunResetTracking.
    st.on_error(ak::ArKitErrorCode::WorldTrackingFailed);
    JAGE_CHECK(st.on_suspend(true) == ak::RunAction::None && !st.failed() && st.reset_on_resume());
    JAGE_CHECK(st.on_suspend(false) == ak::RunAction::RunResetTracking && st.camera_on() && !st.reset_on_resume());

    // Process-wide permission gate prompts once across repeated open retries while NotDetermined.
    std::atomic<bool> gate{false};
    bool should_prompt = false;
    JAGE_CHECK(ak::check_permission_gated(ak::PermissionState::NotDetermined, gate, should_prompt) == ar::Status::Pending && should_prompt);
    for (int i = 0; i < 5; ++i) {
        JAGE_CHECK(ak::check_permission_gated(ak::PermissionState::NotDetermined, gate, should_prompt) == ar::Status::Pending && !should_prompt);
    }
    JAGE_CHECK(ak::check_permission_gated(ak::PermissionState::Denied, gate, should_prompt) == ar::Status::Unsupported && !should_prompt && !gate.load());
    JAGE_CHECK(ak::check_permission_gated(ak::PermissionState::Authorized, gate, should_prompt) == ar::Status::Ok && !should_prompt && !gate.load());
}
