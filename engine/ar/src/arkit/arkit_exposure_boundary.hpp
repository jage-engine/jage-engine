#pragma once
// Non-ARC exception boundary for AVCaptureDevice exposure-cap configuration (manual 40, "The ARKit backend").
#include <cstdint>
#include <string>

#include "arkit_translate.hpp"

namespace jage::ar::arkit {

struct ExposureApplyResult {
    Status status = Status::Ok;
    std::uint64_t format_id = 0;
    std::int64_t applied_ns = 0;
    std::int64_t min_ns = 0;
    std::int64_t max_ns = 0;
    float max_iso = 0.0f;
    std::string error;
};

struct DeviceExposureSnapshot {
    std::uint64_t format_id = 0;
    std::int64_t live_max_duration_ns = 0;
    std::int64_t min_ns = 0;
    std::int64_t max_ns = 0;
    float iso = 0.0f;
    float max_iso = 0.0f;
    ArKitFocusMode focus_mode = ArKitFocusMode::ContinuousAutoFocus;
};

// Locks AVCaptureDevice, applies or clears activeMaxExposureDuration inside @try/@catch, unlocks on every exit path.
[[nodiscard]] ExposureApplyResult apply_exposure_cap(void* av_capture_device, std::int64_t requested_max_ns) noexcept;

// Reads current activeFormat identity, exposure limits, ISO, and focus mode from AVCaptureDevice.
[[nodiscard]] bool read_device_exposure_state(void* av_capture_device, DeviceExposureSnapshot& out) noexcept;

}  // namespace jage::ar::arkit
