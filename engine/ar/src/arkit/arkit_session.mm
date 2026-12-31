// ARKit device backend on iOS (manual 40, "The ARKit backend"): ARSession lifecycle, pose, projection, YCbCr background, CPU Y-plane, planes, anchors, hit-test, and exposure cap.
#include "arkit_session.hpp"

#import <ARKit/ARKit.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <dispatch/dispatch.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "arkit_exposure_boundary.hpp"
#include "arkit_state.hpp"
#include "arkit_translate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/ios.hpp"
#include "jage/platform/time.hpp"

namespace jage::ar::arkit {
namespace {

static_assert(ARTrackingStateNotAvailable == static_cast<NSInteger>(ArKitTrackingState::NotAvailable));
static_assert(ARTrackingStateLimited == static_cast<NSInteger>(ArKitTrackingState::Limited));
static_assert(ARTrackingStateNormal == static_cast<NSInteger>(ArKitTrackingState::Normal));
static_assert(ARTrackingStateReasonNone == static_cast<NSInteger>(ArKitTrackingReason::None));
static_assert(ARTrackingStateReasonInitializing == static_cast<NSInteger>(ArKitTrackingReason::Initializing));
static_assert(ARTrackingStateReasonExcessiveMotion == static_cast<NSInteger>(ArKitTrackingReason::ExcessiveMotion));
static_assert(ARTrackingStateReasonInsufficientFeatures == static_cast<NSInteger>(ArKitTrackingReason::InsufficientFeatures));
static_assert(ARTrackingStateReasonRelocalizing == static_cast<NSInteger>(ArKitTrackingReason::Relocalizing));
static_assert(ARPlaneAnchorAlignmentHorizontal == static_cast<NSInteger>(ArKitPlaneAlignment::Horizontal));
static_assert(ARPlaneAnchorAlignmentVertical == static_cast<NSInteger>(ArKitPlaneAlignment::Vertical));
static_assert(ARPlaneClassificationNone == static_cast<NSInteger>(ArKitPlaneClassification::None));
static_assert(ARPlaneClassificationWall == static_cast<NSInteger>(ArKitPlaneClassification::Wall));
static_assert(ARPlaneClassificationFloor == static_cast<NSInteger>(ArKitPlaneClassification::Floor));
static_assert(ARPlaneClassificationCeiling == static_cast<NSInteger>(ArKitPlaneClassification::Ceiling));
static_assert(ARPlaneClassificationTable == static_cast<NSInteger>(ArKitPlaneClassification::Table));
static_assert(ARPlaneClassificationSeat == static_cast<NSInteger>(ArKitPlaneClassification::Seat));
static_assert(ARPlaneClassificationWindow == static_cast<NSInteger>(ArKitPlaneClassification::Window));
static_assert(ARPlaneClassificationDoor == static_cast<NSInteger>(ArKitPlaneClassification::Door));
static_assert(ARErrorCodeUnsupportedConfiguration == static_cast<NSInteger>(ArKitErrorCode::UnsupportedConfiguration));
static_assert(ARErrorCodeSensorUnavailable == static_cast<NSInteger>(ArKitErrorCode::SensorUnavailable));
static_assert(ARErrorCodeSensorFailed == static_cast<NSInteger>(ArKitErrorCode::SensorFailed));
static_assert(ARErrorCodeCameraUnauthorized == static_cast<NSInteger>(ArKitErrorCode::CameraUnauthorized));
static_assert(ARErrorCodeWorldTrackingFailed == static_cast<NSInteger>(ArKitErrorCode::WorldTrackingFailed));

constexpr std::size_t kMaxAnchors = 4096;
constexpr CGFloat kProjectionNear = 0.05;
constexpr CGFloat kProjectionFar = 100.0;

std::atomic<bool> g_camera_prompt_requested{false};

ArKitErrorCode map_error_code(NSError* error) noexcept {
    if (error == nil || error.domain == nil || ![error.domain isEqualToString:ARErrorDomain]) {
        return ArKitErrorCode::SensorFailed;
    }
    switch (error.code) {
    case ARErrorCodeUnsupportedConfiguration: return ArKitErrorCode::UnsupportedConfiguration;
    case ARErrorCodeSensorUnavailable: return ArKitErrorCode::SensorUnavailable;
    case ARErrorCodeSensorFailed: return ArKitErrorCode::SensorFailed;
    case ARErrorCodeCameraUnauthorized: return ArKitErrorCode::CameraUnauthorized;
    case ARErrorCodeWorldTrackingFailed: return ArKitErrorCode::WorldTrackingFailed;
    default: return ArKitErrorCode::SensorFailed;
    }
}

std::array<float, 16> copy_mat4(const simd_float4x4& m) noexcept {
    return {m.columns[0].x, m.columns[0].y, m.columns[0].z, m.columns[0].w,
            m.columns[1].x, m.columns[1].y, m.columns[1].z, m.columns[1].w,
            m.columns[2].x, m.columns[2].y, m.columns[2].z, m.columns[2].w,
            m.columns[3].x, m.columns[3].y, m.columns[3].z, m.columns[3].w};
}

simd_float4x4 to_simd_mat4(const std::array<float, 16>& a) noexcept {
    simd_float4x4 m;
    m.columns[0] = simd_make_float4(a[0], a[1], a[2], a[3]);
    m.columns[1] = simd_make_float4(a[4], a[5], a[6], a[7]);
    m.columns[2] = simd_make_float4(a[8], a[9], a[10], a[11]);
    m.columns[3] = simd_make_float4(a[12], a[13], a[14], a[15]);
    return m;
}

UIInterfaceOrientation ui_orientation_from_rotation(std::uint32_t rotation) noexcept {
    switch (rotation & 3u) {
    case 0: return UIInterfaceOrientationPortrait;
    case 1: return UIInterfaceOrientationLandscapeRight;
    case 2: return UIInterfaceOrientationPortraitUpsideDown;
    case 3: return UIInterfaceOrientationLandscapeLeft;
    }
    return UIInterfaceOrientationLandscapeRight;
}

PermissionState current_camera_permission() noexcept {
    switch ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo]) {
    case AVAuthorizationStatusAuthorized: return PermissionState::Authorized;
    case AVAuthorizationStatusNotDetermined: return PermissionState::NotDetermined;
    case AVAuthorizationStatusDenied:
    case AVAuthorizationStatusRestricted: return PermissionState::Denied;
    }
    return PermissionState::Unknown;
}

std::string uuid_string(NSUUID* uuid) {
    if (uuid == nil) return {};
    NSString* s = uuid.UUIDString;
    return (s != nil && s.UTF8String != nullptr) ? std::string(s.UTF8String) : std::string();
}

std::string ns_error_text(NSError* err) {
    if (err == nil) return "unknown error";
    NSString* desc = err.localizedDescription;
    if (desc != nil && desc.UTF8String != nullptr) return std::string(desc.UTF8String);
    return "code " + std::to_string(static_cast<long long>(err.code));
}

ArKitTrackingState map_tracking_state(ARTrackingState s) noexcept {
    switch (s) {
    case ARTrackingStateNormal: return ArKitTrackingState::Normal;
    case ARTrackingStateLimited: return ArKitTrackingState::Limited;
    case ARTrackingStateNotAvailable: return ArKitTrackingState::NotAvailable;
    }
    return ArKitTrackingState::NotAvailable;
}

ArKitTrackingReason map_tracking_reason(ARTrackingStateReason r) noexcept {
    switch (r) {
    case ARTrackingStateReasonNone: return ArKitTrackingReason::None;
    case ARTrackingStateReasonInitializing: return ArKitTrackingReason::Initializing;
    case ARTrackingStateReasonExcessiveMotion: return ArKitTrackingReason::ExcessiveMotion;
    case ARTrackingStateReasonInsufficientFeatures: return ArKitTrackingReason::InsufficientFeatures;
    case ARTrackingStateReasonRelocalizing: return ArKitTrackingReason::Relocalizing;
    }
    return ArKitTrackingReason::None;
}

ArKitPlaneAlignment map_plane_alignment(ARPlaneAnchorAlignment a) noexcept {
    return a == ARPlaneAnchorAlignmentVertical ? ArKitPlaneAlignment::Vertical : ArKitPlaneAlignment::Horizontal;
}

ArKitPlaneClassification map_plane_classification(ARPlaneClassification c) noexcept {
    switch (c) {
    case ARPlaneClassificationNone: return ArKitPlaneClassification::None;
    case ARPlaneClassificationWall: return ArKitPlaneClassification::Wall;
    case ARPlaneClassificationFloor: return ArKitPlaneClassification::Floor;
    case ARPlaneClassificationCeiling: return ArKitPlaneClassification::Ceiling;
    case ARPlaneClassificationTable: return ArKitPlaneClassification::Table;
    case ARPlaneClassificationSeat: return ArKitPlaneClassification::Seat;
    case ARPlaneClassificationWindow: return ArKitPlaneClassification::Window;
    case ARPlaneClassificationDoor: return ArKitPlaneClassification::Door;
    }
    return ArKitPlaneClassification::None;
}

class ArKitSession;

}  // namespace
}  // namespace jage::ar::arkit

@interface JageArKitDelegate : NSObject <ARSessionDelegate, ARSessionObserver>
- (instancetype)initWithOwner:(jage::ar::arkit::ArKitSession*)owner;
- (void)detach;
@end

namespace jage::ar::arkit {
namespace {

class ArKitSession final : public Backend {
public:
    ArKitSession() = default;
    ~ArKitSession() override { destroy(); }

    std::string_view name() const noexcept override { return "arkit"; }

    Status configure(const SessionConfig& config) override {
        @autoreleasepool {
            destroy();
            Status s = Status::Ok;
            {
                const std::lock_guard guard(lock_);
                s = open_locked(config);
            }
            if (s == Status::Ok) {
                platform::set_suspend_listener(this, &ArKitSession::on_suspend, this);
                listening_ = true;
            }
            return s;
        }
    }

    std::vector<CameraConfig> camera_configs() const override {
        const std::lock_guard guard(lock_);
        return configs_;
    }

    Status set_camera(const CameraConfig& config) override {
        @autoreleasepool {
            const std::lock_guard guard(lock_);
            if (session_ == nil || ar_config_ == nil) return Status::NotOpen;
            release_frames_locked();
            for (std::size_t i = 0; i < configs_.size(); ++i) {
                if (!(configs_[i] == config)) continue;
                ar_config_.videoFormat = formats_[i];
                camera_ = config;
                state_.on_set_camera();
                return Status::Ok;
            }
            return Status::NotFound;
        }
    }

    Status set_focus(FocusMode mode) override {
        @autoreleasepool {
            const std::lock_guard guard(lock_);
            if (session_ == nil || ar_config_ == nil) return Status::NotOpen;
            config_.focus = mode;
            ar_config_.autoFocusEnabled = (mode == FocusMode::Auto) ? YES : NO;
            if (state_.on_set_focus(mode)) {
                [session_ runWithConfiguration:ar_config_ options:0];
            }
            return Status::Ok;
        }
    }

    CameraFocus camera_focus() override {
        @autoreleasepool {
            const std::lock_guard guard(lock_);
            if (session_ == nil) return {};
            AVCaptureDevice* dev = [ARWorldTrackingConfiguration configurableCaptureDeviceForPrimaryCamera];
            if (dev != nil) {
                DeviceExposureSnapshot snap;
                if (read_device_exposure_state((__bridge void*)dev, snap)) {
                    return focus_from_av(true, snap.focus_mode, config_.focus);
                }
            }
            return focus_from_av(false, ArKitFocusMode::ContinuousAutoFocus, config_.focus);
        }
    }

    Status set_max_exposure_ns(std::int64_t ns) override {
        @autoreleasepool {
            const std::lock_guard guard(lock_);
            if (session_ == nil) return Status::NotOpen;
            state_.on_set_max_exposure(ns);
            if (ns > 0 && [ARWorldTrackingConfiguration configurableCaptureDeviceForPrimaryCamera] == nil) {
                warn_nil_capture_device_once();
                return Status::Unsupported;
            }
            return Status::Ok;
        }
    }

    CameraExposure camera_exposure() const override {
        const std::lock_guard guard(lock_);
        return state_.camera_exposure();
    }

    Status resume() override {
        @autoreleasepool {
            const std::lock_guard guard(lock_);
            if (session_ == nil || ar_config_ == nil) return Status::NotOpen;
            const RunAction act = state_.on_resume(platform::application_suspended());
            apply_run_action_locked(act);
            return Status::Ok;
        }
    }

    Status pause() override {
        @autoreleasepool {
            const std::lock_guard guard(lock_);
            if (session_ == nil) return Status::NotOpen;
            const RunAction act = state_.on_pause();
            apply_run_action_locked(act);
            release_frames_locked();
            return Status::Ok;
        }
    }

    void set_display(std::uint32_t rotation, std::uint32_t width, std::uint32_t height) override {
        const std::lock_guard guard(lock_);
        display_given_ = true;
        rotation_.store(rotation & 3u, std::memory_order_release);
        view_width_ = width;
        view_height_ = height;
    }

    std::uint32_t display_rotation() const noexcept override { return rotation_.load(std::memory_order_acquire); }

    Status update(std::int64_t, Frame& frame) override {
        JAGE_PROFILE_ZONE("ar.arkit.update", "ar");
        @autoreleasepool {
            const std::lock_guard guard(lock_);
            frame.new_image = false;
            if (session_ == nil) return Status::NotRunning;

            const RunAction reconcile = state_.reconcile_update(platform::application_suspended());
            if (reconcile == RunAction::Pause) {
                apply_run_action_locked(reconcile);
                release_frames_locked();
            } else if (reconcile == RunAction::Run || reconcile == RunAction::RunResetTracking) {
                apply_run_action_locked(reconcile);
            }

            if (!state_.want_running() || !state_.camera_on() || state_.interrupted() || state_.failed()) {
                frame.background.valid = false;
                frame.tracking = frame.index == 0 ? TrackingState::Stopped : TrackingState::Paused;
                if (state_.failed()) frame.failure = state_.error_failure();
                else if (state_.interrupted()) frame.failure = TrackingFailure::CameraUnavailable;
                points_.clear();
                for (Plane& p : planes_) p.tracking = TrackingState::Paused;
                last_tracking_ = frame.tracking;
                return Status::Ok;
            }

            follow_display_locked(active_frame_);
            const bool display_changed = state_.note_display(rotation_.load(std::memory_order_acquire), view_width_, view_height_);

            if (!promote_mailbox_locked()) {
                if (display_changed && active_frame_ != nil) {
                    refresh_display_fields_locked(active_frame_, frame);
                }
                return Status::Ok;
            }

            ARFrame* af = active_frame_;
            if (af == nil) return Status::Ok;
            follow_display_locked(af);
            (void)state_.note_display(rotation_.load(std::memory_order_acquire), view_width_, view_height_);

            frame.new_image = true;
            frame.timestamp_ns = saturate_seconds_to_ns(af.timestamp);
            frame.sensor = {};

            ARCamera* cam = af.camera;
            const ArKitTrackingState ts = map_tracking_state(cam.trackingState);
            const ArKitTrackingReason tr = map_tracking_reason(cam.trackingStateReason);
            translate_tracking(ts, tr, state_.interrupted(), frame.tracking, frame.failure);
            last_tracking_ = frame.tracking;

            const bool is_relocalizing = (ts == ArKitTrackingState::Limited && tr == ArKitTrackingReason::Relocalizing);
            if (state_.step_relocalization(is_relocalizing, platform::monotonic_ns())) {
                core::emit(core::Severity::Info, "ar", "ARKit relocalization exceeded 5 s budget; resetting world tracking");
                apply_run_action_locked(RunAction::RunResetTracking);
            }

            const std::array<float, 16> cam_mat = copy_mat4(cam.transform);
            const Pose physical = pose_from_matrix(cam_mat);
            state_.cache_sensor(physical, frame.tracking == TrackingState::Tracking, cam.exposureDuration);

            update_exposure_locked(cam);

            CVPixelBufferRef pb = af.capturedImage;
            const std::uint32_t w0 = pb != nullptr ? static_cast<std::uint32_t>(CVPixelBufferGetWidthOfPlane(pb, 0)) : 0;
            const std::uint32_t h0 = pb != nullptr ? static_cast<std::uint32_t>(CVPixelBufferGetHeightOfPlane(pb, 0)) : 0;
            const simd_float3x3 K = cam.intrinsics;
            frame.intrinsics = {K.columns[0].x, K.columns[1].y, K.columns[2].x, K.columns[2].y, w0, h0};
            frame.texture_intrinsics = frame.intrinsics;

            frame.background.valid = pb != nullptr && w0 > 0 && h0 > 0;
            frame.background.width = w0;
            frame.background.height = h0;
            frame.background.format = pb != nullptr ? static_cast<std::uint32_t>(CVPixelBufferGetPixelFormatType(pb)) : 0;
            frame.background.buffer = current_buffer_id_;
            frame.background.epoch = state_.epoch();

            refresh_display_fields_locked(af, frame);

            ARLightEstimate* le = af.lightEstimate;
            if (config_.light == LightMode::AmbientIntensity && le != nil) {
                frame.light = light_estimate_from(true, static_cast<double>(le.ambientIntensity), static_cast<double>(le.ambientColorTemperature));
            } else {
                frame.light = {};
            }

            if (locked_pb_ != nullptr) {
                const void* base = CVPixelBufferGetBaseAddressOfPlane(locked_pb_, 0);
                const std::size_t stride = CVPixelBufferGetBytesPerRowOfPlane(locked_pb_, 0);
                const std::size_t bytes = h0 > 0 ? (static_cast<std::size_t>(h0 - 1) * stride + static_cast<std::size_t>(w0)) : 0;
                image_view_.width = w0;
                image_view_.height = h0;
                image_view_.row_stride = static_cast<std::uint32_t>(stride);
                image_view_.timestamp_ns = frame.timestamp_ns;
                image_view_.intrinsics = scaled_intrinsics(frame.intrinsics, w0, h0);
                image_view_.luminance = base != nullptr && bytes > 0 ? std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(base), bytes) : std::span<const std::uint8_t>{};
            } else {
                image_view_ = {};
            }

            rebuild_points_locked(af, frame.tracking);
            rebuild_planes_and_anchors_locked(af, frame.tracking);
            return Status::Ok;
        }
    }

    Status camera_image(ImageView& out) const override {
        const std::lock_guard guard(lock_);
        if (!config_.cpu_image) return Status::Unsupported;
        if (locked_pb_ == nullptr || image_view_.luminance.empty()) return Status::NotFound;
        out = image_view_;
        return Status::Ok;
    }

    Status copy_camera_image(std::span<std::uint8_t> out, ImageView& info) const override {
        const std::lock_guard guard(lock_);
        if (!config_.cpu_image) return Status::Unsupported;
        if (locked_pb_ == nullptr || image_view_.luminance.empty()) return Status::NotFound;
        info = image_view_;
        info.luminance = {};
        if (out.empty()) return Status::Ok;
        return pack_luminance(image_view_, out) ? Status::Ok : Status::InvalidArgument;
    }

    Status camera_texture(PlatformImage& out) const override {
        @autoreleasepool {
            const std::lock_guard guard(lock_);
            if (active_frame_ == nil || !state_.want_running() || !state_.camera_on() || state_.interrupted() || state_.failed()) return Status::NotFound;
            CVPixelBufferRef pb = active_frame_.capturedImage;
            if (pb == nullptr) return Status::NotFound;
            out = {};
            out.handle = static_cast<void*>(pb);
            out.width = static_cast<std::uint32_t>(CVPixelBufferGetWidthOfPlane(pb, 0));
            out.height = static_cast<std::uint32_t>(CVPixelBufferGetHeightOfPlane(pb, 0));
            out.format = static_cast<std::uint32_t>(CVPixelBufferGetPixelFormatType(pb));
            out.buffer = current_buffer_id_;
            out.epoch = state_.epoch();
            return Status::Ok;
        }
    }

    BufferStats buffer_stats() const override {
        const std::lock_guard guard(lock_);
        return state_.buffer_stats();
    }

    std::span<const Plane> planes() const noexcept JAGE_LIFETIMEBOUND override { return planes_; }
    std::span<const FeaturePoint> points() const noexcept JAGE_LIFETIMEBOUND override { return points_; }

    Status hit_test(const Frame& frame, Vec2 screen, std::vector<Hit>& out) const override {
        @autoreleasepool {
            const std::lock_guard guard(lock_);
            out.clear();
            if (session_ == nil || active_frame_ == nil || frame.tracking != TrackingState::Tracking) return Status::Ok;
            Vec3 origin{};
            Vec3 direction{};
            if (!screen_ray(frame, screen, origin, direction)) return Status::Ok;
            const simd_float3 simd_origin = simd_make_float3(origin.x, origin.y, origin.z);
            const simd_float3 simd_dir = simd_make_float3(direction.x, direction.y, direction.z);

            std::unordered_set<std::uint64_t> seen_planes;
            const auto collect = [&](ARRaycastTarget target) {
                ARRaycastQuery* query = [[ARRaycastQuery alloc] initWithOrigin:simd_origin
                                                                     direction:simd_dir
                                                                allowingTarget:target
                                                                     alignment:ARRaycastTargetAlignmentAny];
                NSArray<ARRaycastResult*>* results = [session_ raycast:query];
                for (ARRaycastResult* r in results) {
                    RawHit raw;
                    raw.world_transform = copy_mat4(r.worldTransform);
                    if (r.anchor != nil && [r.anchor isKindOfClass:[ARPlaneAnchor class]]) {
                        const std::string key = uuid_string(r.anchor.identifier);
                        const auto it = plane_ids_.find(key);
                        const std::uint64_t pid = it != plane_ids_.end() ? it->second : 0;
                        if (pid != 0 && !seen_planes.insert(pid).second) continue;
                        raw.is_plane = true;
                        raw.trackable = pid;
                    } else {
                        raw.is_plane = false;
                        raw.trackable = 0;
                    }
                    out.push_back(translate_hit(raw, origin, direction, frame.camera.rotation));
                }
            };
            collect(ARRaycastTargetExistingPlaneGeometry);
            collect(ARRaycastTargetEstimatedPlane);
            std::sort(out.begin(), out.end(), [](const Hit& a, const Hit& b) { return a.distance < b.distance; });
            return Status::Ok;
        }
    }

    Status create_anchor(const Pose& pose, std::uint64_t trackable, std::uint64_t& id) override {
        @autoreleasepool {
            const std::lock_guard guard(lock_);
            if (session_ == nil || !state_.want_running() || !state_.camera_on()) return Status::NotRunning;
            if (anchors_.size() >= kMaxAnchors) return Status::ResourceExhausted;
            if (last_tracking_ != TrackingState::Tracking) return Status::NotTracking;
            if (trackable != 0) {
                const Plane* parent = nullptr;
                for (const Plane& p : planes_) {
                    if (p.id == trackable) { parent = &p; break; }
                }
                if (parent == nullptr) return Status::NotFound;
                id = next_anchor_id_++;
                AnchorRecord rec;
                rec.info = {id, pose, TrackingState::Tracking, trackable};
                rec.local_offset = compose(inverse(parent->center), pose);
                anchors_.emplace(id, std::move(rec));
                return Status::Ok;
            }
            const simd_float4x4 m = to_simd_mat4(matrix_from_pose(pose));
            ARAnchor* ar_anchor = [[ARAnchor alloc] initWithTransform:m];
            [session_ addAnchor:ar_anchor];
            id = next_anchor_id_++;
            AnchorRecord rec;
            rec.info = {id, pose, TrackingState::Tracking, 0};
            rec.native_anchor = ar_anchor;
            rec.native_uuid = uuid_string(ar_anchor.identifier);
            anchors_.emplace(id, std::move(rec));
            return Status::Ok;
        }
    }

    Status anchor(std::uint64_t id, AnchorInfo& out) const override {
        const std::lock_guard guard(lock_);
        const auto it = anchors_.find(id);
        if (it == anchors_.end()) return Status::NotFound;
        out = effective_anchor_info_locked(it->second);
        return Status::Ok;
    }

    Status remove_anchor(std::uint64_t id) override {
        @autoreleasepool {
            const std::lock_guard guard(lock_);
            const auto it = anchors_.find(id);
            if (it == anchors_.end()) return Status::NotFound;
            if (session_ != nil && it->second.native_anchor != nil) {
                [session_ removeAnchor:it->second.native_anchor];
            }
            anchors_.erase(it);
            return Status::Ok;
        }
    }

    std::vector<AnchorInfo> anchors() const override {
        const std::lock_guard guard(lock_);
        std::vector<AnchorInfo> out;
        out.reserve(anchors_.size());
        for (const auto& [id, rec] : anchors_) {
            (void)id;
            out.push_back(effective_anchor_info_locked(rec));
        }
        return out;
    }

    Status start_video(std::string_view) override { return Status::Unsupported; }
    Status stop_video() override { return Status::Unsupported; }

    void set_sensor_reads(bool on) override {
        const std::lock_guard guard(lock_);
        state_.set_sensor_reads(on);
    }

    void read_sensor(Frame& frame) override {
        const std::lock_guard guard(lock_);
        state_.read_sensor(frame);
    }

    void read_sensor_pose(Frame& frame) override {
        const std::lock_guard guard(lock_);
        state_.read_sensor_pose(frame);
    }

    // Called from JageArKitDelegate on delegateQueue (acquires mailbox_lock_ only).
    void on_delegate_frame(ARFrame* frame) {
        if (frame == nil) return;
        const std::lock_guard guard(mailbox_lock_);
        latest_frame_ = frame;
        latest_token_.token = ++next_frame_token_;
        latest_token_.timestamp_ns = saturate_seconds_to_ns(frame.timestamp);
    }

    // Called from JageArKitDelegate on delegateQueue (never calls [session pause]).
    void on_delegate_interrupted() {
        const std::lock_guard guard(lock_);
        state_.on_interruption_began();
        release_frames_locked();
    }

    void on_delegate_interruption_ended() {
        const std::lock_guard guard(lock_);
        state_.on_interruption_ended();
    }

    void on_delegate_error(NSError* error) {
        const std::lock_guard guard(lock_);
        const ArKitErrorCode code = map_error_code(error);
        core::emit(core::Severity::Error, "ar", "ARKit session failed (" + std::to_string(static_cast<long long>(error != nil ? error.code : 0)) + "): " + ns_error_text(error));
        state_.on_error(code);
        release_frames_locked();
    }

private:
    struct AnchorRecord {
        AnchorInfo info{};
        Pose local_offset{};
        ARAnchor* native_anchor = nil;
        std::string native_uuid;
        bool native_tracked = true;
    };

    static void on_suspend(bool suspended, void* user) {
        @autoreleasepool {
            auto* self = static_cast<ArKitSession*>(user);
            const std::lock_guard guard(self->lock_);
            if (self->session_ == nil) return;
            const RunAction act = self->state_.on_suspend(suspended);
            if (act == RunAction::Pause) {
                self->apply_run_action_locked(act);
                self->release_frames_locked();
            } else if (act == RunAction::Run || act == RunAction::RunResetTracking) {
                self->apply_run_action_locked(act);
            }
        }
    }

    void destroy() {
        @autoreleasepool {
            if (listening_) {
                platform::set_suspend_listener(this, nullptr, nullptr);
                listening_ = false;
            }
            // Detach before lock_ to prevent AB-BA inversion with delegate callbacks (_owner_lock -> lock_).
            JageArKitDelegate* old_delegate = delegate_;
            if (old_delegate != nil) [old_delegate detach];
            ARSession* old_session = nil;
            {
                const std::lock_guard guard(lock_);
                old_session = session_;
                state_.on_close();
                release_frames_locked();
                anchors_.clear();
                planes_.clear();
                points_.clear();
                plane_ids_.clear();
                buffer_ids_.clear();
                configs_.clear();
                formats_.clear();
                delegate_ = nil;
                delegate_queue_ = nil;
                ar_config_ = nil;
                session_ = nil;
                last_tracking_ = TrackingState::Stopped;
                display_given_ = false;
                view_width_ = 0;
                view_height_ = 0;
                nil_device_warned_ = false;
            }
            if (old_session != nil) {
                old_session.delegate = nil;
                [old_session pause];
            }
        }
    }

    Status open_locked(const SessionConfig& config) {
        config_ = config;
        if (![ARWorldTrackingConfiguration isSupported]) {
            core::emit(core::Severity::Error, "ar", "ARKit world tracking is not supported on this device");
            return Status::Unsupported;
        }
        bool should_prompt = false;
        const PermissionState perm = current_camera_permission();
        const Status perm_status = check_permission_gated(perm, g_camera_prompt_requested, should_prompt);
        if (should_prompt) {
            [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
                                     completionHandler:^(BOOL) {
                                         g_camera_prompt_requested.store(false, std::memory_order_release);
                                     }];
        }
        if (perm_status != Status::Ok) {
            if (perm_status == Status::Unsupported) {
                core::emit(core::Severity::Error, "ar", "camera permission is denied or restricted for ARKit");
            }
            return perm_status;
        }

        NSArray<ARVideoFormat*>* supported = [ARWorldTrackingConfiguration supportedVideoFormats];
        configs_.clear();
        formats_.clear();
        for (ARVideoFormat* f in supported) {
            const CGSize sz = f.imageResolution;
            const std::uint32_t w = sz.width > 0.0 ? static_cast<std::uint32_t>(sz.width) : 0;
            const std::uint32_t h = sz.height > 0.0 ? static_cast<std::uint32_t>(sz.height) : 0;
            const std::uint32_t fps = f.framesPerSecond > 0 ? static_cast<std::uint32_t>(f.framesPerSecond) : 30;
            if (w == 0 || h == 0) continue;
            CameraConfig cc;
            cc.image_width = w;
            cc.image_height = h;
            cc.texture_width = w;
            cc.texture_height = h;
            cc.min_fps = fps;
            cc.max_fps = fps;
            cc.facing = Facing::Back;
            cc.stabilization = false;
            configs_.push_back(cc);
            formats_.push_back(f);
        }
        if (configs_.empty()) {
            core::emit(core::Severity::Error, "ar", "ARKit offers no supported video formats");
            return Status::Unsupported;
        }
        camera_ = configs_.front();

        state_.on_configure(config);
        ar_config_ = [[ARWorldTrackingConfiguration alloc] init];
        ar_config_.worldAlignment = ARWorldAlignmentGravity;
        ar_config_.autoFocusEnabled = (config.focus == FocusMode::Auto) ? YES : NO;
        ar_config_.planeDetection = config.plane_detection ? ARPlaneDetectionHorizontal : ARPlaneDetectionNone;
        ar_config_.lightEstimationEnabled = (config.light == LightMode::AmbientIntensity) ? YES : NO;
        ar_config_.videoHDRAllowed = NO;
        ar_config_.environmentTexturing = AREnvironmentTexturingNone;
        ar_config_.frameSemantics = ARFrameSemanticNone;

        delegate_queue_ = dispatch_queue_create("jage.arkit", DISPATCH_QUEUE_SERIAL);
        delegate_ = [[JageArKitDelegate alloc] initWithOwner:this];
        session_ = [[ARSession alloc] init];
        session_.delegateQueue = delegate_queue_;
        session_.delegate = delegate_;

        if (config.max_exposure_ns > 0 && [ARWorldTrackingConfiguration configurableCaptureDeviceForPrimaryCamera] == nil) {
            warn_nil_capture_device_once();
        }
        return Status::Ok;
    }

    void warn_nil_capture_device_once() {
        if (nil_device_warned_) return;
        nil_device_warned_ = true;
        core::emit(core::Severity::Warning, "ar", "ARKit configurableCaptureDeviceForPrimaryCamera is nil (device has no ultra-wide camera): exposure cap not applied");
    }

    void apply_run_action_locked(RunAction act) {
        if (session_ == nil || ar_config_ == nil) return;
        switch (act) {
        case RunAction::None: break;
        case RunAction::Run: [session_ runWithConfiguration:ar_config_ options:0]; break;
        case RunAction::RunResetTracking: [session_ runWithConfiguration:ar_config_ options:ARSessionRunOptionResetTracking]; break;
        case RunAction::Pause: [session_ pause]; break;
        }
    }

    void unlock_active_pb_locked() {
        if (locked_pb_ != nullptr) {
            CVPixelBufferUnlockBaseAddress(locked_pb_, kCVPixelBufferLock_ReadOnly);
            locked_pb_ = nullptr;
        }
        image_view_ = {};
    }

    void release_frames_locked() {
        unlock_active_pb_locked();
        std::uint64_t rel_active = 0;
        std::uint64_t rel_mailbox = 0;
        {
            const std::lock_guard mguard(mailbox_lock_);
            latest_frame_ = nil;
            latest_token_ = {};
        }
        active_frame_ = nil;
        current_buffer_id_ = 0;
        buffer_ids_.clear();
        state_.release_all_frames(rel_active, rel_mailbox);
    }

    bool promote_mailbox_locked() {
        ARFrame* incoming = nil;
        FrameToken incoming_token{};
        {
            const std::lock_guard mguard(mailbox_lock_);
            if (latest_frame_ == nil || latest_token_.token == 0) return false;
            incoming = latest_frame_;
            incoming_token = latest_token_;
            latest_frame_ = nil;
            latest_token_ = {};
        }
        (void)state_.push_mailbox(incoming_token);
        std::uint64_t released_active = 0;
        FrameToken promoted{};
        if (!state_.promote_mailbox(released_active, promoted)) return false;

        unlock_active_pb_locked();
        active_frame_ = incoming;
        CVPixelBufferRef pb = active_frame_.capturedImage;
        if (pb != nullptr) {
            const auto key = reinterpret_cast<std::uintptr_t>(pb);
            auto [it, inserted] = buffer_ids_.emplace(key, next_buffer_id_);
            if (inserted) ++next_buffer_id_;
            current_buffer_id_ = it->second;
            if (config_.cpu_image) {
                if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
                    locked_pb_ = pb;
                }
            }
        } else {
            current_buffer_id_ = 0;
        }
        return true;
    }

    void follow_display_locked(ARFrame* af) {
        if (display_given_) return;
        std::uint32_t rot = 1;
        std::uint32_t w = 0;
        std::uint32_t h = 0;
        if (platform::ios::active_display(rot, w, h)) {
            rotation_.store(rot & 3u, std::memory_order_release);
            view_width_ = w;
            view_height_ = h;
            return;
        }
        std::uint32_t img_w = camera_.image_width;
        std::uint32_t img_h = camera_.image_height;
        if (af != nil && af.camera != nil) {
            const CGSize res = af.camera.imageResolution;
            if (res.width > 0.0 && res.height > 0.0) {
                img_w = static_cast<std::uint32_t>(res.width);
                img_h = static_cast<std::uint32_t>(res.height);
            }
        }
        const DisplaySelection sel = resolve_display(false, platform::ScreenOrientation::Unknown, 0, 0, img_w, img_h);
        rotation_.store(sel.rotation & 3u, std::memory_order_release);
        view_width_ = sel.width;
        view_height_ = sel.height;
    }

    void refresh_display_fields_locked(ARFrame* af, Frame& frame) {
        if (af == nil || af.camera == nil) return;
        const std::uint32_t rot = rotation_.load(std::memory_order_acquire);
        const std::uint32_t vw = view_width_ > 0 ? view_width_ : frame.background.width;
        const std::uint32_t vh = view_height_ > 0 ? view_height_ : frame.background.height;
        frame.view_width = vw;
        frame.view_height = vh;

        const std::array<float, 16> cam_mat = copy_mat4(af.camera.transform);
        frame.camera = display_camera_pose(pose_from_matrix(cam_mat), rot);

        if (vw == 0 || vh == 0) return;
        const CGSize viewport = CGSizeMake(static_cast<CGFloat>(vw), static_cast<CGFloat>(vh));
        simd_float4x4 proj{};
        CGAffineTransform disp = CGAffineTransformIdentity;
        if (@available(iOS 27.0, *)) {
            const CGFloat angle = static_cast<CGFloat>(view_rotation_angle(rot));
            proj = [af.camera projectionMatrixForViewRotationAngle:angle viewportSize:viewport zNear:kProjectionNear zFar:kProjectionFar];
            disp = [af displayTransformForViewRotationAngle:angle viewportSize:viewport];
        } else {
            const UIInterfaceOrientation orient = ui_orientation_from_rotation(rot);
            proj = [af.camera projectionMatrixForOrientation:orient viewportSize:viewport zNear:kProjectionNear zFar:kProjectionFar];
            disp = [af displayTransformForOrientation:orient viewportSize:viewport];
        }
        const std::array<float, 16> proj_arr = copy_mat4(proj);
        frame.lens = lens_from_gl(proj_arr);
        const Affine2D affine{static_cast<double>(disp.a), static_cast<double>(disp.b), static_cast<double>(disp.c),
                              static_cast<double>(disp.d), static_cast<double>(disp.tx), static_cast<double>(disp.ty)};
        if (!display_transform_to_uvs(affine, frame.background.uv)) {
            background_uvs(rot, vw, vh, frame.background.width, frame.background.height, Facing::Back, frame.background.uv);
        }
    }

    void update_exposure_locked(ARCamera* cam) {
        JAGE_PROFILE_ZONE("ar.arkit.exposure", "ar");
        AVCaptureDevice* dev = [ARWorldTrackingConfiguration configurableCaptureDeviceForPrimaryCamera];
        const std::int64_t last_exp_ns = state_.camera_exposure().last_exposure_ns;
        const float offset = cam != nil ? cam.exposureOffset : 0.0f;
        if (dev == nil) {
            (void)state_.evaluate_exposure_cap(false, 0, 0, 0, 0);
            state_.note_frame_telemetry(last_exp_ns, 0.0f, 0.0f, offset);
            return;
        }
        DeviceExposureSnapshot snap;
        if (!read_device_exposure_state((__bridge void*)dev, snap)) {
            state_.note_frame_telemetry(last_exp_ns, 0.0f, 0.0f, offset);
            return;
        }
        const ExposureDecision dec = state_.evaluate_exposure_cap(true, snap.format_id, snap.live_max_duration_ns, snap.min_ns, snap.max_ns);
        if (dec.should_apply) {
            const ExposureApplyResult res = apply_exposure_cap((__bridge void*)dev, dec.target_ns);
            if (res.status == Status::Ok) {
                state_.note_exposure_applied(res.format_id, res.applied_ns, res.min_ns, res.max_ns);
                snap.max_iso = res.max_iso;
                const double req_ms = static_cast<double>(dec.target_ns) * 1e-6;
                const double app_ms = static_cast<double>(res.applied_ns) * 1e-6;
                const double min_ms = static_cast<double>(res.min_ns) * 1e-6;
                const double max_ms = static_cast<double>(res.max_ns) * 1e-6;
                core::emit(core::Severity::Info, "ar",
                           "ARKit exposure cap applied: requested " + std::to_string(req_ms) + " ms, applied " + std::to_string(app_ms) +
                               " ms (device range " + std::to_string(min_ms) + ".." + std::to_string(max_ms) + " ms)");
            } else {
                core::emit(core::Severity::Warning, "ar", "ARKit exposure cap configuration failed: " + res.error);
            }
        }
        state_.note_frame_telemetry(last_exp_ns, snap.iso, snap.max_iso, offset);
    }

    void rebuild_points_locked(ARFrame* af, TrackingState tracking) {
        points_.clear();
        if (tracking != TrackingState::Tracking || af == nil || af.rawFeaturePoints == nil) return;
        ARPointCloud* cloud = af.rawFeaturePoints;
        const NSUInteger n = cloud.count;
        const simd_float3* pts = cloud.points;
        const std::uint64_t* ids = cloud.identifiers;
        if (n == 0 || pts == nullptr || ids == nullptr) return;
        points_.reserve(static_cast<std::size_t>(n));
        for (NSUInteger i = 0; i < n; ++i) {
            points_.push_back({fold_point_id(ids[i]), {pts[i].x, pts[i].y, pts[i].z}, 1.0f});
        }
    }

    void rebuild_planes_and_anchors_locked(ARFrame* af, TrackingState tracking) {
        JAGE_PROFILE_ZONE("ar.arkit.planes", "ar");
        planes_.clear();
        if (af == nil) return;
        std::unordered_map<std::string, ARAnchor*> live_by_uuid;
        std::unordered_map<std::uint64_t, const Plane*> plane_by_id;
        NSArray<ARAnchor*>* frame_anchors = af.anchors;
        for (ARAnchor* a in frame_anchors) {
            const std::string key = uuid_string(a.identifier);
            if (!key.empty()) live_by_uuid.emplace(key, a);
            if (!config_.plane_detection || ![a isKindOfClass:[ARPlaneAnchor class]]) continue;
            ARPlaneAnchor* pa = static_cast<ARPlaneAnchor*>(a);
            auto [it, inserted] = plane_ids_.emplace(key, next_plane_id_);
            if (inserted) ++next_plane_id_;

            RawPlane raw;
            raw.id = it->second;
            raw.alignment = map_plane_alignment(pa.alignment);
            raw.classification = map_plane_classification(pa.classification);
            raw.transform = copy_mat4(pa.transform);
            raw.center = {pa.center.x, pa.center.y, pa.center.z};
            ARPlaneExtent* ext = pa.planeExtent;
            if (ext != nil) {
                raw.extent_width = ext.width;
                raw.extent_height = ext.height;
                raw.rotation_y = ext.rotationOnYAxis;
            }
            std::vector<Vec3> boundary;
            ARPlaneGeometry* geom = pa.geometry;
            if (geom != nil && geom.boundaryVertexCount > 0 && geom.boundaryVertices != nullptr) {
                const NSUInteger vn = geom.boundaryVertexCount;
                const simd_float3* verts = geom.boundaryVertices;
                boundary.reserve(static_cast<std::size_t>(vn));
                for (NSUInteger i = 0; i < vn; ++i) {
                    boundary.push_back({verts[i].x, verts[i].y, verts[i].z});
                }
                raw.boundary_vertices = boundary;
            }
            Plane p = translate_plane(raw);
            p.tracking = tracking == TrackingState::Tracking ? TrackingState::Tracking : TrackingState::Paused;
            planes_.push_back(std::move(p));
        }
        for (const Plane& p : planes_) plane_by_id.emplace(p.id, &p);

        for (auto& [anchor_id, rec] : anchors_) {
            (void)anchor_id;
            if (rec.info.trackable != 0) {
                const auto pit = plane_by_id.find(rec.info.trackable);
                if (pit == plane_by_id.end()) {
                    rec.info.tracking = TrackingState::Stopped;
                } else {
                    rec.info.pose = compose(pit->second->center, rec.local_offset);
                    rec.info.tracking = tracking == TrackingState::Tracking ? TrackingState::Tracking : TrackingState::Paused;
                }
            } else {
                const auto ait = live_by_uuid.find(rec.native_uuid);
                if (ait == live_by_uuid.end()) {
                    rec.info.tracking = TrackingState::Paused;
                } else {
                    ARAnchor* na = ait->second;
                    const std::array<float, 16> mat = copy_mat4(na.transform);
                    rec.info.pose = pose_from_matrix(mat);
                    BOOL tracked = YES;
                    if ([na conformsToProtocol:@protocol(ARTrackable)]) {
                        id<ARTrackable> trackable_anchor = static_cast<id>(na);
                        tracked = trackable_anchor.isTracked;
                    }
                    rec.native_tracked = tracked != NO;
                    rec.info.tracking = (tracking == TrackingState::Tracking && rec.native_tracked) ? TrackingState::Tracking : TrackingState::Paused;
                }
            }
        }
    }

    AnchorInfo effective_anchor_info_locked(const AnchorRecord& rec) const noexcept {
        AnchorInfo out = rec.info;
        if (!state_.want_running() || !state_.camera_on() || state_.interrupted() || state_.failed() || last_tracking_ != TrackingState::Tracking) {
            if (out.tracking != TrackingState::Stopped) out.tracking = TrackingState::Paused;
        }
        return out;
    }

    mutable std::mutex lock_;
    mutable std::mutex mailbox_lock_;
    ArKitState state_;
    SessionConfig config_{};
    CameraConfig camera_{};
    std::vector<CameraConfig> configs_;
    std::vector<ARVideoFormat*> formats_;

    ARSession* session_ = nil;
    ARWorldTrackingConfiguration* ar_config_ = nil;
    dispatch_queue_t delegate_queue_ = nil;
    JageArKitDelegate* delegate_ = nil;
    bool listening_ = false;
    bool nil_device_warned_ = false;

    ARFrame* latest_frame_ = nil;
    FrameToken latest_token_{};
    std::uint64_t next_frame_token_ = 0;

    ARFrame* active_frame_ = nil;
    CVPixelBufferRef locked_pb_ = nullptr;
    ImageView image_view_{};
    std::unordered_map<std::uintptr_t, std::uint64_t> buffer_ids_;
    std::uint64_t next_buffer_id_ = 1;
    std::uint64_t current_buffer_id_ = 0;

    bool display_given_ = false;
    std::atomic<std::uint32_t> rotation_{1};
    std::uint32_t view_width_ = 0;
    std::uint32_t view_height_ = 0;
    TrackingState last_tracking_ = TrackingState::Stopped;

    std::vector<Plane> planes_;
    std::vector<FeaturePoint> points_;
    std::unordered_map<std::string, std::uint64_t> plane_ids_;
    std::uint64_t next_plane_id_ = 1;
    std::map<std::uint64_t, AnchorRecord> anchors_;
    std::uint64_t next_anchor_id_ = 1;
};

}  // namespace

std::unique_ptr<Backend> make_session() { return std::make_unique<ArKitSession>(); }

}  // namespace jage::ar::arkit

@implementation JageArKitDelegate {
    std::mutex _owner_lock;
    jage::ar::arkit::ArKitSession* _owner;
}

- (instancetype)initWithOwner:(jage::ar::arkit::ArKitSession*)owner {
    self = [super init];
    if (self != nil) _owner = owner;
    return self;
}

- (void)detach {
    const std::lock_guard guard(_owner_lock);
    _owner = nullptr;
}

- (void)session:(ARSession*)session didUpdateFrame:(ARFrame*)frame {
    (void)session;
    const std::lock_guard guard(_owner_lock);
    if (_owner != nullptr) _owner->on_delegate_frame(frame);
}

- (void)sessionWasInterrupted:(ARSession*)session {
    (void)session;
    const std::lock_guard guard(_owner_lock);
    if (_owner != nullptr) _owner->on_delegate_interrupted();
}

- (void)sessionInterruptionEnded:(ARSession*)session {
    (void)session;
    const std::lock_guard guard(_owner_lock);
    if (_owner != nullptr) _owner->on_delegate_interruption_ended();
}

- (BOOL)sessionShouldAttemptRelocalization:(ARSession*)session {
    (void)session;
    return YES;
}

- (void)session:(ARSession*)session didFailWithError:(NSError*)error {
    (void)session;
    const std::lock_guard guard(_owner_lock);
    if (_owner != nullptr) _owner->on_delegate_error(error);
}

@end
