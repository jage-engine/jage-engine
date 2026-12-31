// ARCore's numbers as JAGE's values (manual 40, "The ARCore backend").
#include "arcore_translate.hpp"

namespace jage::ar::arcore {

Pose pose_from_raw(std::span<const float, 7> raw) noexcept { return {{raw[4], raw[5], raw[6]}, {raw[0], raw[1], raw[2], raw[3]}}; }

void raw_from_pose(const Pose& pose, std::span<float, 7> raw) noexcept {
    raw[0] = pose.rotation.x;
    raw[1] = pose.rotation.y;
    raw[2] = pose.rotation.z;
    raw[3] = pose.rotation.w;
    raw[4] = pose.position.x;
    raw[5] = pose.position.y;
    raw[6] = pose.position.z;
}

TrackingState tracking_from(std::int32_t v) noexcept { return v >= 0 && v <= 2 ? static_cast<TrackingState>(v) : TrackingState::Stopped; }
TrackingFailure failure_from(std::int32_t v) noexcept { return v >= 0 && v <= 5 ? static_cast<TrackingFailure>(v) : TrackingFailure::BadState; }
PlaneType plane_type_from(std::int32_t v) noexcept { return v >= 0 && v <= 2 ? static_cast<PlaneType>(v) : PlaneType::HorizontalUp; }
Facing facing_from(std::int32_t v) noexcept { return v == 1 ? Facing::Front : Facing::Back; }
ThermalStatus thermal_from(std::int32_t v) noexcept { return v >= 0 && v <= 6 ? static_cast<ThermalStatus>(v) : ThermalStatus::Unknown; }
std::uint32_t target_fps_filter() noexcept { return kTargetFps30 | kTargetFps60; }

Status status_from(std::int32_t s) noexcept {
    switch (s) {
    case kSuccess: return Status::Ok;
    case kErrorInvalidArgument: return Status::InvalidArgument;
    case kErrorSessionPaused: return Status::NotRunning;
    case kErrorSessionNotPaused: return Status::NotPaused;
    case kErrorNotTracking: return Status::NotTracking;
    case kErrorResourceExhausted: return Status::ResourceExhausted;
    case kErrorNotYetAvailable: return Status::NotFound;
    default: return Status::Unsupported;
    }
}

std::string_view status_text(std::int32_t s) noexcept {
    switch (s) {
    case kSuccess: return "AR_SUCCESS";
    case kErrorInvalidArgument: return "AR_ERROR_INVALID_ARGUMENT";
    case kErrorFatal: return "AR_ERROR_FATAL";
    case kErrorSessionPaused: return "AR_ERROR_SESSION_PAUSED";
    case kErrorSessionNotPaused: return "AR_ERROR_SESSION_NOT_PAUSED";
    case kErrorNotTracking: return "AR_ERROR_NOT_TRACKING";
    case kErrorUnsupportedConfiguration: return "AR_ERROR_UNSUPPORTED_CONFIGURATION";
    case kErrorCameraPermissionNotGranted: return "AR_ERROR_CAMERA_PERMISSION_NOT_GRANTED";
    case kErrorDeadlineExceeded: return "AR_ERROR_DEADLINE_EXCEEDED";
    case kErrorResourceExhausted: return "AR_ERROR_RESOURCE_EXHAUSTED";
    case kErrorNotYetAvailable: return "AR_ERROR_NOT_YET_AVAILABLE";
    case kErrorCameraNotAvailable: return "AR_ERROR_CAMERA_NOT_AVAILABLE";
    case kErrorIllegalState: return "AR_ERROR_ILLEGAL_STATE";
    case kErrorSessionUnsupported: return "AR_ERROR_SESSION_UNSUPPORTED";
    case kUnavailableArcoreNotInstalled: return "AR_UNAVAILABLE_ARCORE_NOT_INSTALLED";
    case kUnavailableDeviceNotCompatible: return "AR_UNAVAILABLE_DEVICE_NOT_COMPATIBLE";
    case kUnavailableApkTooOld: return "AR_UNAVAILABLE_APK_TOO_OLD";
    case kUnavailableSdkTooOld: return "AR_UNAVAILABLE_SDK_TOO_OLD";
    case kUnavailableUserDeclinedInstallation: return "AR_UNAVAILABLE_USER_DECLINED_INSTALLATION";
    default: return "an ArStatus this build does not name";
    }
}

Availability availability_from(std::int32_t v) noexcept {
    switch (v) {
    case kAvailabilityUnknownChecking: return Availability::Checking;
    case kAvailabilityInstalled: return Availability::Installed;
    case kAvailabilityNotInstalled:
    case kAvailabilityApkTooOld: return Availability::NeedsInstall;
    default: return Availability::Unsupported;
    }
}

std::string_view availability_text(std::int32_t v) noexcept {
    switch (v) {
    case kAvailabilityUnknownError: return "AR_AVAILABILITY_UNKNOWN_ERROR";
    case kAvailabilityUnknownChecking: return "AR_AVAILABILITY_UNKNOWN_CHECKING";
    case kAvailabilityUnknownTimedOut: return "AR_AVAILABILITY_UNKNOWN_TIMED_OUT";
    case kAvailabilityUnsupported: return "AR_AVAILABILITY_UNSUPPORTED_DEVICE_NOT_CAPABLE";
    case kAvailabilityNotInstalled: return "AR_AVAILABILITY_SUPPORTED_NOT_INSTALLED";
    case kAvailabilityApkTooOld: return "AR_AVAILABILITY_SUPPORTED_APK_TOO_OLD";
    case kAvailabilityInstalled: return "AR_AVAILABILITY_SUPPORTED_INSTALLED";
    default: return "an ArAvailability this build does not name";
    }
}

}  // namespace jage::ar::arcore
