#pragma once
// The ARCore backend over a table of ARCore's C functions and the app's Java shell (manual 40, "The ARCore backend"); the host tests it with stand-ins.
#include <arcore_c_api.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>

#include "jage/ar/backend.hpp"

namespace jage::ar::arcore {

#define JAGE_ARCORE_FUNCTIONS(X)                                                                                                                              \
    X(ArCoreApk_checkAvailability) X(ArCoreApk_requestInstall) X(ArSession_create) X(ArSession_destroy) X(ArSession_configure) X(ArSession_resume)            \
    X(ArSession_pause) X(ArSession_update) X(ArSession_setDisplayGeometry) X(ArSession_setCameraConfig) X(ArSession_getSupportedCameraConfigsWithFilter)      \
    X(ArSession_acquireNewAnchor) X(ArSession_getAllTrackables) X(ArConfig_create) X(ArConfig_destroy) X(ArConfig_setLightEstimationMode)                     \
    X(ArConfig_setPlaneFindingMode) X(ArConfig_setUpdateMode) X(ArConfig_setTextureUpdateMode) X(ArConfig_setFocusMode) X(ArConfig_setDepthMode)              \
    X(ArCameraConfigList_create) X(ArCameraConfigList_destroy) X(ArCameraConfigList_getSize) X(ArCameraConfigList_getItem) X(ArCameraConfig_create)           \
    X(ArCameraConfig_destroy) X(ArCameraConfig_getImageDimensions) X(ArCameraConfig_getTextureDimensions) X(ArCameraConfig_getFpsRange)                       \
    X(ArCameraConfig_getFacingDirection) X(ArCameraConfigFilter_create) X(ArCameraConfigFilter_destroy) X(ArCameraConfigFilter_setTargetFps)                  \
    X(ArCameraConfigFilter_setDepthSensorUsage) X(ArCameraConfigFilter_setStereoCameraUsage) X(ArCameraConfigFilter_setFacingDirection) X(ArFrame_create)    \
    X(ArFrame_destroy) X(ArFrame_getTimestamp) X(ArFrame_acquireCamera) X(ArFrame_getLightEstimate) X(ArFrame_hitTest) X(ArFrame_acquirePointCloud)           \
    X(ArFrame_getHardwareBuffer) X(ArCamera_getDisplayOrientedPose) X(ArCamera_getTrackingState) X(ArCamera_getTrackingFailureReason)                        \
    X(ArCamera_getProjectionMatrix) X(ArCamera_getImageIntrinsics) X(ArCamera_getTextureIntrinsics) X(ArCamera_release) X(ArCameraIntrinsics_create) X(ArCameraIntrinsics_destroy)            \
    X(ArCameraIntrinsics_getFocalLength) X(ArCameraIntrinsics_getPrincipalPoint) X(ArCameraIntrinsics_getImageDimensions) X(ArPose_create) X(ArPose_destroy) \
    X(ArPose_getPoseRaw) X(ArLightEstimate_create) X(ArLightEstimate_destroy) X(ArLightEstimate_getState) X(ArLightEstimate_getPixelIntensity)               \
    X(ArLightEstimate_getColorCorrection) X(ArPointCloud_getNumberOfPoints) X(ArPointCloud_getData) X(ArPointCloud_getPointIds) X(ArPointCloud_release)       \
    X(ArTrackableList_create) X(ArTrackableList_destroy) X(ArTrackableList_getSize) X(ArTrackableList_acquireItem) X(ArTrackable_release)                     \
    X(ArTrackable_getType) X(ArTrackable_getTrackingState) X(ArTrackable_acquireNewAnchor) X(ArPlane_acquireSubsumedBy) X(ArPlane_getType)                    \
    X(ArPlane_getCenterPose) X(ArPlane_getExtentX) X(ArPlane_getExtentZ) X(ArPlane_getPolygonSize) X(ArPlane_getPolygon) X(ArPlane_isPoseInPolygon)          \
    X(ArHitResultList_create) X(ArHitResultList_destroy) X(ArHitResultList_getSize) X(ArHitResultList_getItem) X(ArHitResult_create) X(ArHitResult_destroy)  \
    X(ArHitResult_getDistance) X(ArHitResult_getHitPose) X(ArHitResult_acquireTrackable) X(ArAnchor_getPose) X(ArAnchor_getTrackingState) X(ArAnchor_detach) \
    X(ArAnchor_release) X(ArFrame_acquireCameraImage) X(ArImage_getFormat) X(ArImage_getWidth) X(ArImage_getHeight) X(ArImage_getNumberOfPlanes)        \
    X(ArImage_getPlaneData) X(ArImage_getPlaneRowStride) X(ArImage_getPlanePixelStride) X(ArImage_getTimestamp) X(ArImage_release)     \
    X(ArFrame_getDisplayGeometryChanged) X(ArFrame_transformCoordinates2d) X(ArCamera_getPose) X(ArFrame_acquireImageMetadata) X(ArImageMetadata_getConstEntry)    \
    X(ArImageMetadata_release) X(ArSession_isImageStabilizationModeSupported)

// The C API's functions, typed from the header: on Android resolved from the app's libarcore_sdk_c.so, in the host tests stand-ins.
struct Api {
#define JAGE_ARCORE_MEMBER(name) decltype(&::name) name = nullptr;
    JAGE_ARCORE_FUNCTIONS(JAGE_ARCORE_MEMBER)
#undef JAGE_ARCORE_MEMBER
    // The NDK's AHardwareBuffer_acquire, _release and _describe (width, height, format) for the frames' camera buffers.
    void (*buffer_acquire)(void* buffer) = nullptr;
    void (*buffer_release)(void* buffer) = nullptr;
    void (*buffer_describe)(const void* buffer, std::uint32_t* width, std::uint32_t* height, std::uint32_t* format) = nullptr;
};

// The app's side: the calling thread's JNIEnv and the activity, and the shell's jagePermission and jageDisplay (manual 04, "The Java shell").
class Shell {
public:
    virtual ~Shell() = default;
    virtual bool java(void*& env, void*& activity, std::string& error) = 0;
    [[nodiscard]] virtual int camera_permission() = 0;  // 1 granted, 0 refused, -1 asked and not answered
    virtual bool display(std::array<std::int32_t, 3>& rotation_width_height) = 0;
    // The install flow outlives one open: requested once, asked again after the application paused and resumed.
    bool install_requested = false;
    std::uint64_t install_resumes = 0;
};

// The backend over `api` and `shell`, which outlive it; the session pauses inside the platform's suspension (platform::set_suspend_listener).
[[nodiscard]] std::unique_ptr<Backend> make_session(const Api& api, Shell& shell);

}  // namespace jage::ar::arcore
