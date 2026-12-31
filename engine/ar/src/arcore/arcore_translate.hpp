#pragma once
// ARCore's numbers as JAGE's values (manual 40, "The ARCore backend"): compiled on every platform, so the host tests the conversions.
#include <cstdint>
#include <span>
#include <string_view>

#include "jage/ar/ar.hpp"

namespace jage::ar::arcore {

// arcore_c_api.h of the pinned SDK; the Android build checks every value against the header.
constexpr std::int32_t kSuccess = 0, kErrorInvalidArgument = -1, kErrorFatal = -2, kErrorSessionPaused = -3, kErrorSessionNotPaused = -4, kErrorNotTracking = -5,
                       kErrorUnsupportedConfiguration = -8, kErrorCameraPermissionNotGranted = -9, kErrorDeadlineExceeded = -10, kErrorResourceExhausted = -11,
                       kErrorNotYetAvailable = -12, kErrorCameraNotAvailable = -13, kErrorIllegalState = -20, kErrorSessionUnsupported = -25,
                       kUnavailableArcoreNotInstalled = -100, kUnavailableDeviceNotCompatible = -101, kUnavailableApkTooOld = -103, kUnavailableSdkTooOld = -104,
                       kUnavailableUserDeclinedInstallation = -105;
constexpr std::int32_t kAvailabilityUnknownError = 0, kAvailabilityUnknownChecking = 1, kAvailabilityUnknownTimedOut = 2, kAvailabilityUnsupported = 100,
                       kAvailabilityNotInstalled = 201, kAvailabilityApkTooOld = 202, kAvailabilityInstalled = 203;
constexpr std::int32_t kInstallInstalled = 0, kInstallRequested = 1;
constexpr std::uint32_t kTargetFps30 = 0x0001, kTargetFps60 = 0x0002;
constexpr std::int32_t kThermalError = -1;  // ATHERMAL_STATUS_ERROR of android/thermal.h; NONE is 0 to SHUTDOWN 6 as ThermalStatus
// camera/NdkCameraMetadataTags.h: ACAMERA_SENSOR_EXPOSURE_TIME and ACAMERA_SENSOR_ROLLING_SHUTTER_SKEW (int64 ns), ACAMERA_TYPE_INT64
constexpr std::uint32_t kTagExposureTime = 0xE0000, kTagRollingShutterSkew = 0xE001A;
constexpr std::uint32_t kTagAfMode = 0x10007, kTagFocusDistance = 0x80003;
constexpr std::uint8_t kMetadataByte = 0, kMetadataFloat = 2, kMetadataInt64 = 3;

// ArPose_getPoseRaw's order: qx, qy, qz, qw, tx, ty, tz.
[[nodiscard]] Pose pose_from_raw(std::span<const float, 7> raw) noexcept;
void raw_from_pose(const Pose& pose, std::span<float, 7> raw) noexcept;
// Out of range values: Stopped, BadState, HorizontalUp, Back, Unknown.
[[nodiscard]] TrackingState tracking_from(std::int32_t v) noexcept;
[[nodiscard]] TrackingFailure failure_from(std::int32_t v) noexcept;
[[nodiscard]] PlaneType plane_type_from(std::int32_t v) noexcept;
[[nodiscard]] Facing facing_from(std::int32_t v) noexcept;
[[nodiscard]] ThermalStatus thermal_from(std::int32_t v) noexcept;
// ArCameraConfigFilter_setTargetFps's bits for a request: 30 and 60 both, so the session's pick sees every rate.
[[nodiscard]] std::uint32_t target_fps_filter() noexcept;
[[nodiscard]] Status status_from(std::int32_t ar_status) noexcept;
[[nodiscard]] std::string_view status_text(std::int32_t ar_status) noexcept;

// What a session open does with ArCoreApk_checkAvailability's answer.
enum class Availability : std::uint8_t { Checking, Installed, NeedsInstall, Unsupported };
[[nodiscard]] Availability availability_from(std::int32_t v) noexcept;
[[nodiscard]] std::string_view availability_text(std::int32_t v) noexcept;

}  // namespace jage::ar::arcore
