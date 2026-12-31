// The session report (manual 40, "The session report"): the device proof of a backend as diagnostic lines, one per camera frame.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>

#include "jage/ar/report.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/time.hpp"

namespace jage::ar {
namespace {

constexpr std::int64_t kPendingWaitNs = 100000000;
constexpr std::int64_t kIdleWaitNs = 1000000;

const char* tracking_text(TrackingState t) {
    switch (t) {
    case TrackingState::Tracking: return "tracking";
    case TrackingState::Paused: return "paused";
    case TrackingState::Stopped: return "stopped";
    }
    return "?";
}

const char* failure_text(TrackingFailure f) {
    switch (f) {
    case TrackingFailure::None: return "none";
    case TrackingFailure::BadState: return "bad-state";
    case TrackingFailure::InsufficientLight: return "insufficient-light";
    case TrackingFailure::ExcessiveMotion: return "excessive-motion";
    case TrackingFailure::InsufficientFeatures: return "insufficient-features";
    case TrackingFailure::CameraUnavailable: return "camera-unavailable";
    }
    return "?";
}

const char* thermal_text(ThermalStatus s) {
    switch (s) {
    case ThermalStatus::None: return "none";
    case ThermalStatus::Light: return "light";
    case ThermalStatus::Moderate: return "moderate";
    case ThermalStatus::Severe: return "severe";
    case ThermalStatus::Critical: return "critical";
    case ThermalStatus::Emergency: return "emergency";
    case ThermalStatus::Shutdown: return "shutdown";
    case ThermalStatus::Unknown: return "unknown";
    }
    return "?";
}

float distance(Vec3 a, Vec3 b) {
    const float x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return std::sqrt(x * x + y * y + z * z);
}

void info(const std::string& line) { core::emit(core::Severity::Info, "ar", line); }

}  // namespace

std::string image_text(const ImageView* image, Status status) {
    if (image == nullptr) return " image none (" + std::string(status_name(status)) + ")";
    char b[256];
    const Intrinsics& k = image->intrinsics;
    std::snprintf(b, sizeof b, " image %ux%u t %lld stride %u y-mean %.2f intrinsics %.2f %.2f %.2f %.2f", image->width, image->height, static_cast<long long>(image->timestamp_ns),
                  image->row_stride, luminance_mean(*image), static_cast<double>(k.fx), static_cast<double>(k.fy), static_cast<double>(k.cx), static_cast<double>(k.cy));
    return b;
}

std::string background_text(const Background& b) {
    if (!b.valid) return " background none";
    char t[256];
    std::snprintf(t, sizeof t, " background %ux%u format 0x%x buffer %llu epoch %u uv (%.4f, %.4f) (%.4f, %.4f) (%.4f, %.4f) (%.4f, %.4f)", b.width, b.height, b.format,
                  static_cast<unsigned long long>(b.buffer), b.epoch, static_cast<double>(b.uv[0].x), static_cast<double>(b.uv[0].y), static_cast<double>(b.uv[1].x),
                  static_cast<double>(b.uv[1].y), static_cast<double>(b.uv[2].x), static_cast<double>(b.uv[2].y), static_cast<double>(b.uv[3].x), static_cast<double>(b.uv[3].y));
    return t;
}

std::string frame_line(const Frame& f, const ImageView* image, Status image_status, std::span<const FeaturePoint> points) {
    const float error = reprojection_error(f, points);
    char r[96];
    if (std::isnan(error)) std::snprintf(r, sizeof r, " reprojection none");
    else std::snprintf(r, sizeof r, " reprojection %.2f px over %zu points", static_cast<double>(error), points.size());
    return frame_line(f) + image_text(image, image_status) + background_text(f.background) + r;
}

std::string frame_line(const Frame& f) {
    char b[512];
    const Vec3 p = f.camera.position;
    const Quat q = f.camera.rotation;
    std::snprintf(b, sizeof b, "frame %llu t %lld tracking %s failure %s pose (%.4f, %.4f, %.4f) (%.4f, %.4f, %.4f, %.4f) lens (%.4f, %.4f, %.4f, %.4f) light %s %.3f (%.3f, %.3f, %.3f) thermal %s headroom %.3f",
                  static_cast<unsigned long long>(f.index), static_cast<long long>(f.timestamp_ns), tracking_text(f.tracking), failure_text(f.failure), static_cast<double>(p.x),
                  static_cast<double>(p.y), static_cast<double>(p.z), static_cast<double>(q.x), static_cast<double>(q.y), static_cast<double>(q.z), static_cast<double>(q.w),
                  static_cast<double>(f.lens.scale_x), static_cast<double>(f.lens.scale_y), static_cast<double>(f.lens.offset_x), static_cast<double>(f.lens.offset_y),
                  f.light.valid ? "valid" : "invalid", static_cast<double>(f.light.intensity), static_cast<double>(f.light.correction.x), static_cast<double>(f.light.correction.y),
                  static_cast<double>(f.light.correction.z), thermal_text(f.thermal.status), static_cast<double>(f.thermal.headroom));
    return b;
}

namespace {
const char* autofocus_name(std::uint8_t mode) {
    static constexpr const char* kNames[] = {"off", "auto", "macro", "continuous-video", "continuous-picture", "edof"};
    return mode < std::size(kNames) ? kNames[mode] : "unknown";
}
}  // namespace

std::vector<std::string> config_lines(std::span<const CameraConfig> configs, const CameraConfig& chosen, const SessionConfig& config) {
    std::vector<std::string> out;
    char line[256];
    std::snprintf(line, sizeof line, "report: focus %s, camera asked %ux%u at %u fps matched by its %s size, %zu configs", config.focus == FocusMode::Fixed ? "fixed" : "auto",
                  config.camera.width, config.camera.height, config.camera.target_fps, config.camera.match == CameraMatch::Image ? "cpu image" : "texture", configs.size());
    out.emplace_back(line);
    for (std::size_t i = 0; i < configs.size(); ++i) {
        const CameraConfig& k = configs[i];
        std::snprintf(line, sizeof line, "report: config %zu: cpu %ux%u, texture %ux%u, %u-%u fps, %s, stabilization %s%s", i, k.image_width, k.image_height, k.texture_width,
                      k.texture_height, k.min_fps, k.max_fps, k.facing == Facing::Back ? "back" : "front", k.stabilization ? "yes" : "no", k == chosen ? ", chosen" : "");
        out.emplace_back(line);
    }
    return out;
}

std::string focus_line(const CameraFocus& f) {
    if (!f.valid) return "report: focus in use unknown (no image metadata)";
    char line[160];
    std::snprintf(line, sizeof line, "report: focus in use: autofocus %s, lens at %.3f diopters", autofocus_name(f.autofocus), static_cast<double>(f.diopters));
    return line;
}

std::string exposure_line(const CameraExposure& e) {
    char line[256];
    const double last_ms = static_cast<double>(e.last_exposure_ns) / 1e6;
    if (!e.cap_supported) {
        if (e.requested_max_ns > 0) {
            std::snprintf(line, sizeof line, "report: exposure_cap: unsupported (no ultra-wide camera), last %.3f ms, iso %.1f/%.1f, offset %.3f", last_ms, static_cast<double>(e.iso),
                          static_cast<double>(e.max_iso), static_cast<double>(e.exposure_offset));
        } else {
            std::snprintf(line, sizeof line, "report: exposure_cap: unsupported, last %.3f ms, iso %.1f/%.1f, offset %.3f", last_ms, static_cast<double>(e.iso),
                          static_cast<double>(e.max_iso), static_cast<double>(e.exposure_offset));
        }
        return line;
    }
    std::snprintf(line, sizeof line, "report: exposure_cap: requested %.3f ms, applied %.3f ms (range %.3f to %.3f ms), last %.3f ms, iso %.1f/%.1f, offset %.3f",
                  static_cast<double>(e.requested_max_ns) / 1e6, static_cast<double>(e.applied_max_ns) / 1e6, static_cast<double>(e.min_ns) / 1e6,
                  static_cast<double>(e.max_ns) / 1e6, last_ms, static_cast<double>(e.iso), static_cast<double>(e.max_iso), static_cast<double>(e.exposure_offset));
    return line;
}

Status run_report(const ReportOptions& o, ReportResult& out) {
    out = ReportResult{};
    const std::int64_t start = platform::monotonic_ns();
    std::uint64_t step = 0;
    const auto now = [&]() -> std::int64_t { return o.hz == 0 ? platform::monotonic_ns() - start : static_cast<std::int64_t>((step / o.hz) * 1000000000u + (step % o.hz) * 1000000000u / o.hz); };
    Session session;
    Status s = Status::Pending;
    for (bool waiting = false; s == Status::Pending;) {
        if (o.pump != nullptr && !o.pump(o.user)) return Status::NotRunning;
        s = session.open(o.config);
        if (s != Status::Pending) break;
        if (!waiting) info("report: the device is not ready, the session opens when it is");
        waiting = true;
        ++step;
        if (now() >= o.timeout_ns) { core::emit(core::Severity::Error, "ar", "report: the session did not open within the timeout"); return s; }
        if (o.hz == 0) platform::sleep_ns(kPendingWaitNs);
    }
    if (s != Status::Ok) { core::emit(core::Severity::Error, "ar", "report: the session does not open: " + std::string(status_name(s))); return s; }
    const CameraConfig c = session.camera_config();
    char head[256];
    std::snprintf(head, sizeof head, "report: backend %s, camera %ux%u (texture %ux%u) at %u-%u fps, %s, %llu frames", std::string(backend_name(session.backend())).c_str(), c.image_width,
                  c.image_height, c.texture_width, c.texture_height, c.min_fps, c.max_fps, c.facing == Facing::Back ? "back" : "front", static_cast<unsigned long long>(o.frames));
    info(head);
    for (const std::string& line : config_lines(session.camera_configs(), c, o.config)) info(line);
    if (session.backend() == BackendKind::ArCore) info("report: " + std::string(kArCoreNotice));
    if ((s = session.resume()) != Status::Ok) { core::emit(core::Severity::Error, "ar", "report: the session does not resume: " + std::string(status_name(s))); return s; }
    bool have_first = false;
    Vec3 first{}, last{};
    while (out.frames < o.frames && session.state() == SessionState::Running) {
        if (o.pump != nullptr && !o.pump(o.user)) break;
        ++step;
        const std::int64_t t = now();
        if (t >= o.timeout_ns) break;
        if ((s = session.update(t)) != Status::Ok) { core::emit(core::Severity::Error, "ar", "report: update: " + std::string(status_name(s))); break; }
        ++out.updates;
        const Frame& f = session.frame();
        if (!f.new_image) {
            if (o.hz == 0) platform::sleep_ns(kIdleWaitNs);
            continue;
        }
        ++out.frames;
        ImageView image;
        const Status image_status = session.camera_image(image);
        const std::span<const FeaturePoint> points = f.tracking == TrackingState::Tracking ? session.points() : std::span<const FeaturePoint>{};
        info(frame_line(f, image_status == Status::Ok ? &image : nullptr, image_status, points));
        if (out.frames == 1 || out.frames == o.frames) {
            out.focus = session.camera_focus();
            info(focus_line(out.focus));
            out.exposure = session.camera_exposure();
            info(exposure_line(out.exposure));
        }
        if (image_status == Status::Ok) out.same_frame += image.timestamp_ns == f.timestamp_ns ? 1u : 0u;
        if (const float e = reprojection_error(f, points); !std::isnan(e)) {
            out.reprojection_max = std::isnan(out.reprojection_max) ? e : std::max(out.reprojection_max, e);
            ++out.reprojection_frames;
        }
        if (!std::isnan(f.thermal.headroom)) {
            out.headroom_min = std::isnan(out.headroom_min) ? f.thermal.headroom : std::min(out.headroom_min, f.thermal.headroom);
            out.headroom_max = std::isnan(out.headroom_max) ? f.thermal.headroom : std::max(out.headroom_max, f.thermal.headroom);
        }
        if (f.tracking != TrackingState::Tracking) continue;
        ++out.tracking;
        if (!have_first) {
            first = last = f.camera.position;
            have_first = true;
        }
        out.path_m += distance(last, f.camera.position);
        out.span_m = std::max(out.span_m, distance(first, f.camera.position));
        last = f.camera.position;
    }
    out.elapsed_ns = now();
    session.close();
    out.buffers = session.buffer_stats();
    const bool ok = out.frames >= o.frames && out.tracking > 0 && out.buffers.held == 0 && out.buffers.acquired == out.buffers.released;
    char tail[480];
    std::snprintf(tail, sizeof tail, "report: %llu of %llu frames in %.2f s, %llu tracking, camera path %.3f m, span %.3f m, headroom %.3f to %.3f, image and frame time equal in %llu frames, reprojection at most %.2f px over %llu frames, buffers acquired %llu released %llu held %u: %s",
                  static_cast<unsigned long long>(out.frames), static_cast<unsigned long long>(o.frames), static_cast<double>(out.elapsed_ns) / 1e9,
                  static_cast<unsigned long long>(out.tracking), static_cast<double>(out.path_m), static_cast<double>(out.span_m), static_cast<double>(out.headroom_min),
                  static_cast<double>(out.headroom_max), static_cast<unsigned long long>(out.same_frame), static_cast<double>(out.reprojection_max),
                  static_cast<unsigned long long>(out.reprojection_frames), static_cast<unsigned long long>(out.buffers.acquired), static_cast<unsigned long long>(out.buffers.released),
                  out.buffers.held, ok ? "passed" : "failed");
    info(tail);
    if (!ok) return out.frames < o.frames ? Status::NotRunning : Status::NotTracking;
    return Status::Ok;
}

}  // namespace jage::ar
