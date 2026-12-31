// Non-ARC exception boundary for AVCaptureDevice.activeMaxExposureDuration (manual 40, "The ARKit backend").
#include "arkit_exposure_boundary.hpp"

#include "jage/core/exceptions.hpp"
#if !JAGE_HAS_EXCEPTIONS
#error "arkit_exposure_boundary.mm requires jage_exception_boundary with exceptions enabled"
#endif

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>

#include <cstdint>

namespace jage::ar::arkit {
namespace {

static_assert(AVCaptureFocusModeLocked == static_cast<NSInteger>(ArKitFocusMode::Locked));
static_assert(AVCaptureFocusModeAutoFocus == static_cast<NSInteger>(ArKitFocusMode::AutoFocus));
static_assert(AVCaptureFocusModeContinuousAutoFocus == static_cast<NSInteger>(ArKitFocusMode::ContinuousAutoFocus));

std::int64_t cmtime_to_ns(CMTime t) noexcept {
    if (!CMTIME_IS_NUMERIC(t)) return 0;
    return saturate_seconds_to_ns(CMTimeGetSeconds(t));
}

ArKitFocusMode map_focus_mode(AVCaptureFocusMode mode) noexcept {
    switch (mode) {
    case AVCaptureFocusModeLocked: return ArKitFocusMode::Locked;
    case AVCaptureFocusModeAutoFocus: return ArKitFocusMode::AutoFocus;
    case AVCaptureFocusModeContinuousAutoFocus: return ArKitFocusMode::ContinuousAutoFocus;
    }
    return ArKitFocusMode::ContinuousAutoFocus;
}

}  // namespace

ExposureApplyResult apply_exposure_cap(void* av_capture_device, std::int64_t requested_max_ns) noexcept {
    ExposureApplyResult result;
    if (av_capture_device == nullptr) {
        result.status = Status::Unsupported;
        return result;
    }
    @autoreleasepool {
        AVCaptureDevice* dev = static_cast<AVCaptureDevice*>(av_capture_device);
        NSError* err = nil;
        if (![dev lockForConfiguration:&err]) {
            result.status = Status::Io;
            if (err != nil && err.localizedDescription != nil && err.localizedDescription.UTF8String != nullptr) {
                result.error = err.localizedDescription.UTF8String;
            } else {
                result.error = "lockForConfiguration failed";
            }
            return result;
        }
        @try {
            AVCaptureDeviceFormat* fmt = dev.activeFormat;
            result.format_id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(fmt));
            if (fmt == nil) {
                result.status = Status::Unsupported;
                result.error = "activeFormat is nil";
            } else {
                const CMTime min_dur = fmt.minExposureDuration;
                const CMTime max_dur = fmt.maxExposureDuration;
                if (!CMTIME_IS_NUMERIC(min_dur) || !CMTIME_IS_NUMERIC(max_dur)) {
                    result.status = Status::Unsupported;
                    result.error = "activeFormat exposure bounds are not numeric";
                } else {
                    result.min_ns = cmtime_to_ns(min_dur);
                    result.max_ns = cmtime_to_ns(max_dur);
                    result.max_iso = fmt.maxISO;
                    if (requested_max_ns <= 0) {
                        dev.activeMaxExposureDuration = kCMTimeInvalid;
                    } else {
                        const CMTime wanted = CMTimeMake(requested_max_ns, 1000000000);
                        const CMTime clamped = CMTimeMaximum(min_dur, CMTimeMinimum(wanted, max_dur));
                        if ([dev isExposureModeSupported:AVCaptureExposureModeContinuousAutoExposure]) {
                            dev.exposureMode = AVCaptureExposureModeContinuousAutoExposure;
                        }
                        dev.activeMaxExposureDuration = clamped;
                    }
                    const CMTime applied = dev.activeMaxExposureDuration;
                    result.applied_ns = CMTIME_IS_NUMERIC(applied) ? cmtime_to_ns(applied) : 0;
                    result.status = Status::Ok;
                }
            }
        } @catch (NSException* ex) {
            result.status = Status::Io;
            NSString* reason = ex != nil ? ex.reason : nil;
            if (reason != nil && reason.UTF8String != nullptr) {
                result.error = reason.UTF8String;
            } else {
                result.error = "AVCaptureDevice exposure configuration raised an exception";
            }
        } @finally {
            [dev unlockForConfiguration];
        }
    }
    return result;
}

bool read_device_exposure_state(void* av_capture_device, DeviceExposureSnapshot& out) noexcept {
    out = {};
    if (av_capture_device == nullptr) return false;
    @autoreleasepool {
        AVCaptureDevice* dev = static_cast<AVCaptureDevice*>(av_capture_device);
        AVCaptureDeviceFormat* fmt = dev.activeFormat;
        out.format_id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(fmt));
        out.live_max_duration_ns = cmtime_to_ns(dev.activeMaxExposureDuration);
        if (fmt != nil) {
            out.min_ns = cmtime_to_ns(fmt.minExposureDuration);
            out.max_ns = cmtime_to_ns(fmt.maxExposureDuration);
            out.max_iso = fmt.maxISO;
        }
        out.iso = dev.ISO;
        out.focus_mode = map_focus_mode(dev.focusMode);
    }
    return true;
}

}  // namespace jage::ar::arkit
