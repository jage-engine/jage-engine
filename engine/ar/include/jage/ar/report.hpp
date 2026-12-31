#pragma once
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <vector>

#include "jage/ar/ar.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The session report (manual 40, "The session report"): a session run for a number of camera frames, one diagnostic line per frame.
namespace jage::ar {

struct ReportOptions {
    SessionConfig config{};
    std::uint64_t frames = 300;                  // camera frames to report
    std::int64_t timeout_ns = 120000000000;      // on the report's clock, from the start of the open
    std::uint32_t hz = 0;                        // 0: the monotonic clock, 1 ms waits between updates; else a stepped clock without waits
    bool (*pump)(void* user) = nullptr;          // before every update: the platform's events; false ends the report (the app quits)
    void* user = nullptr;
};

struct ReportResult {
    std::uint64_t frames = 0, tracking = 0, updates = 0;
    std::int64_t elapsed_ns = 0;
    float path_m = 0;                            // the camera's path over tracking frames
    float span_m = 0;                            // the farthest tracking pose from the first one
    float headroom_min = std::numeric_limits<float>::quiet_NaN(), headroom_max = std::numeric_limits<float>::quiet_NaN();
    BufferStats buffers{};                       // the GPU buffers the backend held, read after the close: every acquire released
    std::uint64_t same_frame = 0;                // frames whose CPU image has the frame's timestamp
    float reprojection_max = std::numeric_limits<float>::quiet_NaN();  // reprojection_error's largest value over the frames that have one
    std::uint64_t reprojection_frames = 0;
    CameraFocus focus{};                         // the camera's focus at the last frame
    CameraExposure exposure{};                   // the camera's exposure cap and telemetry at the last frame
};

// Ok when every frame came, one or more tracked and the closed session holds no buffer; the frame lines and the summary go through core::emit (subsystem "ar").
Status run_report(const ReportOptions& options, ReportResult& out);
// The report's lines on the camera: the focus asked for and the request, then every config with its sizes, fps range, facing and stabilisation.
[[nodiscard]] std::vector<std::string> config_lines(std::span<const CameraConfig> configs, const CameraConfig& chosen, const SessionConfig& config);
[[nodiscard]] std::string focus_line(const CameraFocus& focus);
[[nodiscard]] std::string exposure_line(const CameraExposure& exposure);
[[nodiscard]] std::string frame_line(const Frame& f);
// The frame's line, its CPU image (size, timestamp, row stride, the Y plane's mean and the image's intrinsics, or none with the status), its
// background and the reprojection error over the tracked points (reprojection_error).
[[nodiscard]] std::string frame_line(const Frame& f, const ImageView* image, Status image_status, std::span<const FeaturePoint> points);

}  // namespace jage::ar

JAGE_FP_STRICT_END
