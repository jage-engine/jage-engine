// The ARCore backend's session logic over the function table and the shell (manual 40, "The ARCore backend").
#include "arcore_session.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <vector>

#include "arcore_translate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/time.hpp"

namespace jage::ar::arcore {
namespace {

static_assert(AR_SUCCESS == kSuccess && AR_ERROR_INVALID_ARGUMENT == kErrorInvalidArgument && AR_ERROR_FATAL == kErrorFatal);
static_assert(AR_ERROR_SESSION_PAUSED == kErrorSessionPaused && AR_ERROR_SESSION_NOT_PAUSED == kErrorSessionNotPaused && AR_ERROR_NOT_TRACKING == kErrorNotTracking);
static_assert(AR_ERROR_UNSUPPORTED_CONFIGURATION == kErrorUnsupportedConfiguration && AR_ERROR_CAMERA_PERMISSION_NOT_GRANTED == kErrorCameraPermissionNotGranted);
static_assert(AR_ERROR_DEADLINE_EXCEEDED == kErrorDeadlineExceeded && AR_ERROR_RESOURCE_EXHAUSTED == kErrorResourceExhausted);
static_assert(AR_ERROR_NOT_YET_AVAILABLE == kErrorNotYetAvailable && AR_ERROR_CAMERA_NOT_AVAILABLE == kErrorCameraNotAvailable);
static_assert(AR_ERROR_ILLEGAL_STATE == kErrorIllegalState && AR_ERROR_SESSION_UNSUPPORTED == kErrorSessionUnsupported);
static_assert(AR_UNAVAILABLE_ARCORE_NOT_INSTALLED == kUnavailableArcoreNotInstalled && AR_UNAVAILABLE_DEVICE_NOT_COMPATIBLE == kUnavailableDeviceNotCompatible);
static_assert(AR_UNAVAILABLE_APK_TOO_OLD == kUnavailableApkTooOld && AR_UNAVAILABLE_SDK_TOO_OLD == kUnavailableSdkTooOld);
static_assert(AR_UNAVAILABLE_USER_DECLINED_INSTALLATION == kUnavailableUserDeclinedInstallation);
static_assert(AR_AVAILABILITY_UNKNOWN_ERROR == kAvailabilityUnknownError && AR_AVAILABILITY_UNKNOWN_CHECKING == kAvailabilityUnknownChecking);
static_assert(AR_AVAILABILITY_UNKNOWN_TIMED_OUT == kAvailabilityUnknownTimedOut && AR_AVAILABILITY_UNSUPPORTED_DEVICE_NOT_CAPABLE == kAvailabilityUnsupported);
static_assert(AR_AVAILABILITY_SUPPORTED_NOT_INSTALLED == kAvailabilityNotInstalled && AR_AVAILABILITY_SUPPORTED_APK_TOO_OLD == kAvailabilityApkTooOld);
static_assert(AR_AVAILABILITY_SUPPORTED_INSTALLED == kAvailabilityInstalled);
static_assert(AR_INSTALL_STATUS_INSTALLED == kInstallInstalled && AR_INSTALL_STATUS_INSTALL_REQUESTED == kInstallRequested);
static_assert(static_cast<std::uint32_t>(AR_CAMERA_CONFIG_TARGET_FPS_30) == kTargetFps30 && static_cast<std::uint32_t>(AR_CAMERA_CONFIG_TARGET_FPS_60) == kTargetFps60);
static_assert(AR_TRACKING_STATE_TRACKING == static_cast<int>(TrackingState::Tracking) && AR_TRACKING_STATE_PAUSED == static_cast<int>(TrackingState::Paused));
static_assert(AR_TRACKING_STATE_STOPPED == static_cast<int>(TrackingState::Stopped));
static_assert(AR_TRACKING_FAILURE_REASON_NONE == static_cast<int>(TrackingFailure::None) && AR_TRACKING_FAILURE_REASON_BAD_STATE == static_cast<int>(TrackingFailure::BadState));
static_assert(AR_TRACKING_FAILURE_REASON_INSUFFICIENT_LIGHT == static_cast<int>(TrackingFailure::InsufficientLight));
static_assert(AR_TRACKING_FAILURE_REASON_EXCESSIVE_MOTION == static_cast<int>(TrackingFailure::ExcessiveMotion));
static_assert(AR_TRACKING_FAILURE_REASON_INSUFFICIENT_FEATURES == static_cast<int>(TrackingFailure::InsufficientFeatures));
static_assert(AR_TRACKING_FAILURE_REASON_CAMERA_UNAVAILABLE == static_cast<int>(TrackingFailure::CameraUnavailable));
static_assert(AR_PLANE_HORIZONTAL_UPWARD_FACING == static_cast<int>(PlaneType::HorizontalUp) && AR_PLANE_HORIZONTAL_DOWNWARD_FACING == static_cast<int>(PlaneType::HorizontalDown));
static_assert(AR_PLANE_VERTICAL == static_cast<int>(PlaneType::Vertical));
static_assert(AR_CAMERA_CONFIG_FACING_DIRECTION_BACK == static_cast<int>(Facing::Back) && AR_CAMERA_CONFIG_FACING_DIRECTION_FRONT == static_cast<int>(Facing::Front));

constexpr std::int64_t kRetryNs = 1000000000;
constexpr float kNear = 0.1f, kFar = 100.0f;  // the projection's lens does not depend on them
constexpr std::size_t kMaxAnchors = 4096;
constexpr std::size_t kMaxHeldBuffers = 16;  // ARCore cycles through a few; past this the longest unseen goes back

std::string text(std::string_view what, ArStatus s) { return std::string(what) + ": " + std::string(status_text(s)); }

class ArCoreSession final : public Backend {
public:
    ArCoreSession(const Api& api, Shell& shell) : a_(&api), shell_(shell) {}
    ~ArCoreSession() override { destroy(); }
    std::string_view name() const noexcept override { return "arcore"; }

    Status configure(const SessionConfig& config) override {
        destroy();
        Status s = Status::Ok;
        {
            const std::lock_guard guard(lock_);
            s = open(config);
        }
        if (s == Status::Ok) {
            platform::set_suspend_listener(this, &ArCoreSession::on_suspend, this);
            listening_ = true;
        }
        return s;
    }

    std::vector<CameraConfig> camera_configs() const override {
        const std::lock_guard guard(lock_);
        return configs_;
    }

    Status set_camera(const CameraConfig& config) override {
        const std::lock_guard guard(lock_);
        settle_metadata();
        release_image();
        release_buffers();
        for (std::size_t i = 0; i < configs_.size(); ++i) {
            if (!(configs_[i] == config)) continue;
            const ArStatus st = a_->ArSession_setCameraConfig(session_, handles_[i]);
            if (st != AR_SUCCESS) core::emit(core::Severity::Error, "ar", text("ArSession_setCameraConfig", st));
            if (st == AR_SUCCESS) camera_ = config;
            return status_from(st);
        }
        return Status::NotFound;
    }

    Status resume() override {
        const std::lock_guard guard(lock_);
        want_running_ = true;
        next_try_ = 0;
        return Status::Ok;
    }

    Status pause() override {
        const std::lock_guard guard(lock_);
        want_running_ = false;
        stop_camera("the session pauses");
        return Status::Ok;
    }

    void set_display(std::uint32_t rotation, std::uint32_t width, std::uint32_t height) override {
        const std::lock_guard guard(lock_);
        display_given_ = true;
        apply_display(rotation, width, height);
    }

    std::uint32_t display_rotation() const noexcept override { return rotation_; }

    Status update(std::int64_t, Frame& frame) override {
        const std::lock_guard guard(lock_);
        settle_metadata();
        frame.new_image = false;
        hardware_buffer_ = nullptr;
        if (session_ == nullptr) return Status::NotRunning;
        if (platform::application_suspended()) stop_camera("the activity paused");
        else if (want_running_ && !camera_on_) start_camera(frame);
        if (!camera_on_) {
            frame.tracking = frame.index == 0 ? TrackingState::Stopped : TrackingState::Paused;
            return Status::Ok;
        }
        follow_display();
        const ArStatus st = a_->ArSession_update(session_, frame_);
        if (st != AR_SUCCESS) release_image();
        if (st == AR_ERROR_CAMERA_NOT_AVAILABLE) {
            frame.failure = TrackingFailure::CameraUnavailable;
            frame.tracking = TrackingState::Paused;
            return Status::Ok;
        }
        if (st != AR_SUCCESS) {
            core::emit(core::Severity::Error, "ar", text("ArSession_update", st));
            return status_from(st);
        }
        if (void* buffer = nullptr; a_->buffer_acquire != nullptr && a_->buffer_release != nullptr && a_->buffer_describe != nullptr &&
            a_->ArFrame_getHardwareBuffer(session_, frame_, &buffer) == AR_SUCCESS && buffer != nullptr) hardware_buffer_ = hold_buffer(buffer);
        refresh_uvs();
        std::int64_t timestamp = 0;
        a_->ArFrame_getTimestamp(session_, frame_, &timestamp);
        if (timestamp == 0 || timestamp == frame.timestamp_ns) return Status::Ok;
        frame.new_image = true;
        frame.timestamp_ns = timestamp;
        place_background(frame);
        read_camera(frame);
        release_image();
        if (config_.cpu_image) acquire_image(frame);
        read_light(frame);
        frame.view_width = view_width_;
        frame.view_height = view_height_;
        if (config_.plane_detection) read_planes();
        read_points();
        return Status::Ok;
    }

    Status camera_image(ImageView& out) const override {
        const std::lock_guard guard(lock_);
        if (!config_.cpu_image) return Status::Unsupported;
        if (image_ == nullptr) return Status::NotFound;
        out = view_;
        return Status::Ok;
    }

    Status copy_camera_image(std::span<std::uint8_t> out, ImageView& info) const override {
        const std::lock_guard guard(lock_);
        if (!config_.cpu_image) return Status::Unsupported;
        if (image_ == nullptr) return Status::NotFound;
        info = view_;
        info.luminance = {};
        if (out.empty()) return Status::Ok;
        return pack_luminance(view_, out) ? Status::Ok : Status::InvalidArgument;
    }

    Status camera_texture(PlatformImage& out) const override {
        const std::lock_guard guard(lock_);
        if (hardware_buffer_ == nullptr) return Status::NotFound;
        out = {};
        out.handle = hardware_buffer_->buffer;
        out.width = hardware_buffer_->width;
        out.height = hardware_buffer_->height;
        out.format = hardware_buffer_->format;
        out.buffer = hardware_buffer_->number;
        out.epoch = epoch_;
        return Status::Ok;
    }

    BufferStats buffer_stats() const override {
        const std::lock_guard guard(lock_);
        return {acquired_, released_, static_cast<std::uint32_t>(held_.size()), epoch_};
    }

    std::span<const Plane> planes() const noexcept JAGE_LIFETIMEBOUND override { return planes_; }
    std::span<const FeaturePoint> points() const noexcept JAGE_LIFETIMEBOUND override { return points_; }

    Status hit_test(const Frame& frame, Vec2 screen, std::vector<Hit>& out) const override {
        const std::lock_guard guard(lock_);
        out.clear();
        if (!camera_on_ || frame.tracking != TrackingState::Tracking) return Status::Ok;
        ArHitResultList* list = nullptr;
        ArHitResult* hit = nullptr;
        a_->ArHitResultList_create(session_, &list);
        a_->ArHitResult_create(session_, &hit);
        a_->ArFrame_hitTest(session_, frame_, screen.x, screen.y, list);
        std::int32_t n = 0;
        a_->ArHitResultList_getSize(session_, list, &n);
        for (std::int32_t i = 0; i < n; ++i) {
            a_->ArHitResultList_getItem(session_, list, i, hit);
            ArTrackable* t = nullptr;
            a_->ArHitResult_acquireTrackable(session_, hit, &t);
            if (t == nullptr) continue;
            ArTrackableType type = AR_TRACKABLE_NOT_VALID;
            a_->ArTrackable_getType(session_, t, &type);
            a_->ArHitResult_getHitPose(session_, hit, pose_);
            Hit h;
            bool keep = type == AR_TRACKABLE_POINT;
            if (type == AR_TRACKABLE_PLANE) {
                std::int32_t inside = 0;
                a_->ArPlane_isPoseInPolygon(session_, reinterpret_cast<const ArPlane*>(t), pose_, &inside);
                keep = inside != 0;
                h.trackable = keep ? plane_id(t) : 0;
            }
            if (keep) {
                h.kind = type == AR_TRACKABLE_PLANE ? HitKind::Plane : HitKind::Point;
                h.pose = read_pose();
                a_->ArHitResult_getDistance(session_, hit, &h.distance);
                out.push_back(h);
            }
            a_->ArTrackable_release(t);
        }
        a_->ArHitResult_destroy(hit);
        a_->ArHitResultList_destroy(list);
        return Status::Ok;
    }

    Status create_anchor(const Pose& pose, std::uint64_t trackable, std::uint64_t& id) override {
        const std::lock_guard guard(lock_);
        if (!camera_on_) return Status::NotRunning;
        if (anchors_.size() >= kMaxAnchors) return Status::ResourceExhausted;
        write_pose(pose);
        ::ArAnchor* anchor = nullptr;
        ArStatus st = AR_SUCCESS;
        if (trackable != 0) {
            ArTrackable* t = plane_of(trackable);
            if (t == nullptr) return Status::NotFound;
            st = a_->ArTrackable_acquireNewAnchor(session_, t, pose_, &anchor);
        } else {
            st = a_->ArSession_acquireNewAnchor(session_, pose_, &anchor);
        }
        if (st != AR_SUCCESS) return status_from(st);
        id = next_anchor_++;
        anchors_.emplace(id, AnchorEntry{anchor, trackable});
        return Status::Ok;
    }

    Status anchor(std::uint64_t id, AnchorInfo& out) const override {
        const std::lock_guard guard(lock_);
        return read_anchor(id, out);
    }

    Status remove_anchor(std::uint64_t id) override {
        const std::lock_guard guard(lock_);
        const auto it = anchors_.find(id);
        if (it == anchors_.end()) return Status::NotFound;
        a_->ArAnchor_detach(session_, it->second.anchor);
        a_->ArAnchor_release(it->second.anchor);
        anchors_.erase(it);
        return Status::Ok;
    }

    std::vector<AnchorInfo> anchors() const override {
        const std::lock_guard guard(lock_);
        std::vector<AnchorInfo> out;
        for (const auto& [id, entry] : anchors_) {
            AnchorInfo info;
            if (read_anchor(id, info) == Status::Ok) out.push_back(info);
        }
        return out;
    }

    Status start_video(std::string_view) override { return Status::Unsupported; }
    Status stop_video() override { return Status::Unsupported; }

    Status set_focus(FocusMode mode) override {
        const std::lock_guard guard(lock_);
        if (session_ == nullptr) return Status::NotOpen;
        const FocusMode was = config_.focus;
        config_.focus = mode;
        const ArStatus st = apply_config();
        if (st == AR_SUCCESS) return Status::Ok;
        core::emit(core::Severity::Error, "ar", text("ArSession_configure", st));
        config_.focus = was;
        (void)apply_config();
        return status_from(st);
    }

    // The autofocus mode and the lens's focus distance of the latest image, from its metadata.
    CameraFocus camera_focus() override {
        const std::lock_guard guard(lock_);
        CameraFocus out;
        if (!camera_on_ || session_ == nullptr) return out;
        ArImageMetadata* metadata = nullptr;
        if (a_->ArFrame_acquireImageMetadata(session_, frame_, &metadata) != AR_SUCCESS || metadata == nullptr) return out;
        ArImageMetadata_const_entry e{};
        if (a_->ArImageMetadata_getConstEntry(session_, metadata, kTagAfMode, &e) == AR_SUCCESS && e.type == kMetadataByte && e.count >= 1 && e.data.u8 != nullptr) {
            out.autofocus = e.data.u8[0];
            out.valid = true;
        }
        e = {};
        if (a_->ArImageMetadata_getConstEntry(session_, metadata, kTagFocusDistance, &e) == AR_SUCCESS && e.type == kMetadataFloat && e.count >= 1 && e.data.f != nullptr)
            out.diopters = e.data.f[0];
        a_->ArImageMetadata_release(metadata);
        return out;
    }

    Status set_max_exposure_ns(std::int64_t ns) override {
        const std::lock_guard guard(lock_);
        if (session_ == nullptr) return Status::NotOpen;
        return ns <= 0 ? Status::Ok : Status::Unsupported;
    }

    CameraExposure camera_exposure() const override { return {}; }

    void set_sensor_reads(bool on) override {
        const std::lock_guard guard(lock_);
        settle_metadata();
        sensor_reads_ = on;
        physical_valid_ = false;
    }

    // The physical pose while the camera tracks, and the image's exposure and rolling shutter skew from its metadata.
    // Read at once, outside the ring of deferred values, so the frames still waiting for the writer keep theirs.
    void read_sensor(Frame& frame) override {
        const std::lock_guard guard(lock_);
        ArImageMetadata* metadata = acquire_sensor(frame);
        if (metadata == nullptr) return;
        SensorValues v;
        read_metadata(metadata, v);
        a_->ArImageMetadata_release(metadata);
        frame.sensor.present |= v.present;
        frame.sensor.exposure_ns = v.exposure_ns;
        frame.sensor.rolling_shutter_skew_ns = v.skew_ns;
    }

    // The metadata is acquired now (7 us on a Pixel 8a); its entries (100 us) are read by the next thread that comes by before the next
    // ArSession_update, which invalidates them: the motion sensor thread (service_sensor), the writer, or this update itself.
    void read_sensor_deferred(Frame& frame, void*& token) override {
        const std::lock_guard guard(lock_);
        token = nullptr;
        ArImageMetadata* metadata = acquire_sensor(frame);
        if (metadata == nullptr) return;
        pending_metadata_ = metadata;
        pending_token_ = ++last_token_;
        token = reinterpret_cast<void*>(static_cast<std::uintptr_t>(pending_token_));
    }

    void read_sensor_pose(Frame& frame) override {
        const std::lock_guard guard(lock_);
        frame.sensor = {};
        if (physical_valid_ && frame.tracking == TrackingState::Tracking) frame.sensor.physical = physical_, frame.sensor.present = kSensorPose;
    }

    void service_sensor() override {
        const std::lock_guard guard(lock_);
        settle_metadata();
    }

    void resolve_sensor(void* token, CameraSensor* out) override {
        if (token == nullptr) return;
        const auto id = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(token));
        const std::lock_guard guard(lock_);
        if (id == pending_token_) settle_metadata();
        const SensorValues& v = resolved_[id % kResolved];
        if (out == nullptr || v.token != id) return;
        out->present |= v.present;
        if ((v.present & kSensorExposure) != 0) out->exposure_ns = v.exposure_ns;
        if ((v.present & kSensorSkew) != 0) out->rolling_shutter_skew_ns = v.skew_ns;
    }

private:
    struct SensorValues {
        std::uint64_t token = 0;
        std::uint8_t present = 0;
        std::int64_t exposure_ns = 0, skew_ns = 0;
    };
    struct AnchorEntry {
        ::ArAnchor* anchor = nullptr;
        std::uint64_t trackable = 0;
    };

    Status open(const SessionConfig& config) {
        config_ = config;
        void* env = nullptr;
        void* activity = nullptr;
        if (std::string error; !shell_.java(env, activity, error)) {
            core::emit(core::Severity::Error, "ar", error);
            return Status::Unsupported;
        }
        if (const Status s = ready(env, activity); s != Status::Ok) return s;
        ArStatus st = a_->ArSession_create(env, activity, &session_);
        if (st != AR_SUCCESS) {
            session_ = nullptr;
            core::emit(core::Severity::Error, "ar", text("ArSession_create", st));
            return status_from(st);
        }
        st = apply_config();
        if (st != AR_SUCCESS) {
            core::emit(core::Severity::Error, "ar", text("ArSession_configure", st));
            release_all();
            return status_from(st);
        }
        a_->ArFrame_create(session_, &frame_);
        a_->ArPose_create(session_, nullptr, &pose_);
        a_->ArLightEstimate_create(session_, &light_);
        list_configs(Facing::Back);
        list_configs(Facing::Front);
        return Status::Ok;
    }

    // Inside the platform's suspension: on Android in onPause, which waits for it, so the camera is back with the system when the activity paused.
    static void on_suspend(bool suspended, void* user) {
        auto* self = static_cast<ArCoreSession*>(user);
        if (!suspended) return;
        const std::lock_guard guard(self->lock_);
        self->stop_camera("the activity paused");
    }

    // Availability and install (developers.google.com/ar/develop/c/enable-arcore): Ok once installed, Pending while ARCore checks or installs.
    Status ready(void* env, void* activity) {
        ArAvailability availability = AR_AVAILABILITY_UNKNOWN_ERROR;
        a_->ArCoreApk_checkAvailability(env, activity, &availability);
        switch (availability_from(availability)) {
        case Availability::Checking: return Status::Pending;
        case Availability::Installed: shell_.install_requested = false; return Status::Ok;
        case Availability::Unsupported:
            core::emit(core::Severity::Error, "ar", "ARCore is not available on this device: " + std::string(availability_text(availability)));
            return Status::Unsupported;
        case Availability::NeedsInstall: break;
        }
        // the second request waits until the install activity paused this one and it resumed again
        if (shell_.install_requested && (platform::application_suspended() || platform::application_resumes() == shell_.install_resumes)) return Status::Pending;
        ArInstallStatus install = AR_INSTALL_STATUS_INSTALLED;
        const ArStatus st = a_->ArCoreApk_requestInstall(env, activity, shell_.install_requested ? 0 : 1, &install);
        if (st != AR_SUCCESS) {
            shell_.install_requested = false;
            core::emit(core::Severity::Error, "ar", text("Google Play Services for AR is not installed", st));
            return Status::Unsupported;
        }
        if (install == AR_INSTALL_STATUS_INSTALL_REQUESTED) {
            if (!shell_.install_requested) core::emit(core::Severity::Info, "ar", "Google Play Services for AR is installing; the session opens when the activity resumes");
            shell_.install_requested = true;
            shell_.install_resumes = platform::application_resumes();
            return Status::Pending;
        }
        shell_.install_requested = false;
        return Status::Ok;
    }

    ArStatus apply_config() {
        ArConfig* c = nullptr;
        a_->ArConfig_create(session_, &c);
        a_->ArConfig_setTextureUpdateMode(session_, c, AR_TEXTURE_UPDATE_MODE_EXPOSE_HARDWARE_BUFFER);
        a_->ArConfig_setUpdateMode(session_, c, AR_UPDATE_MODE_LATEST_CAMERA_IMAGE);
        a_->ArConfig_setPlaneFindingMode(session_, c, config_.plane_detection ? AR_PLANE_FINDING_MODE_HORIZONTAL : AR_PLANE_FINDING_MODE_DISABLED);
        a_->ArConfig_setLightEstimationMode(session_, c, config_.light == LightMode::AmbientIntensity ? AR_LIGHT_ESTIMATION_MODE_AMBIENT_INTENSITY : AR_LIGHT_ESTIMATION_MODE_DISABLED);
        a_->ArConfig_setFocusMode(session_, c, config_.focus == FocusMode::Fixed ? AR_FOCUS_MODE_FIXED : AR_FOCUS_MODE_AUTO);
        a_->ArConfig_setDepthMode(session_, c, AR_DEPTH_MODE_DISABLED);
        const ArStatus st = a_->ArSession_configure(session_, c);
        a_->ArConfig_destroy(c);
        return st;
    }

    // The frame's physical pose while tracking, and its image metadata acquired (null when ARCore has none); under lock_.
    ArImageMetadata* acquire_sensor(Frame& frame) {
        frame.sensor = {};
        if (!camera_on_ || session_ == nullptr) return nullptr;
        if (physical_valid_ && frame.tracking == TrackingState::Tracking) {
            frame.sensor.physical = physical_;
            frame.sensor.present |= kSensorPose;
        }
        settle_metadata();
        ArImageMetadata* metadata = nullptr;
        if (a_->ArFrame_acquireImageMetadata(session_, frame_, &metadata) != AR_SUCCESS) return nullptr;
        return metadata;
    }

    void read_metadata(const ArImageMetadata* metadata, SensorValues& v) {
        const auto read = [&](std::uint32_t tag, std::int64_t& value, std::uint8_t flag) {
            ArImageMetadata_const_entry e{};
            if (session_ == nullptr || a_->ArImageMetadata_getConstEntry(session_, metadata, tag, &e) != AR_SUCCESS || e.type != kMetadataInt64 || e.count < 1 ||
                e.data.i64 == nullptr || e.data.i64[0] < 0)
                return;
            value = e.data.i64[0];
            v.present = static_cast<std::uint8_t>(v.present | flag);
        };
        read(kTagExposureTime, v.exposure_ns, kSensorExposure);
        read(kTagRollingShutterSkew, v.skew_ns, kSensorSkew);
    }

    // Reads the entries of the metadata acquired for the latest frame and releases it; under lock_, before anything that moves ARCore on.
    void settle_metadata() {
        if (pending_metadata_ == nullptr) return;
        SensorValues& v = resolved_[pending_token_ % kResolved];
        v = {};
        v.token = pending_token_;
        read_metadata(pending_metadata_, v);
        a_->ArImageMetadata_release(pending_metadata_);
        pending_metadata_ = nullptr;
        pending_token_ = 0;
    }

    void list_configs(Facing facing) {
        ArCameraConfigFilter* filter = nullptr;
        ArCameraConfigList* list = nullptr;
        a_->ArCameraConfigFilter_create(session_, &filter);
        a_->ArCameraConfigFilter_setTargetFps(session_, filter, target_fps_filter());
        a_->ArCameraConfigFilter_setDepthSensorUsage(session_, filter, AR_CAMERA_CONFIG_DEPTH_SENSOR_USAGE_DO_NOT_USE);
        a_->ArCameraConfigFilter_setStereoCameraUsage(session_, filter, AR_CAMERA_CONFIG_STEREO_CAMERA_USAGE_DO_NOT_USE);
        a_->ArCameraConfigFilter_setFacingDirection(session_, filter, facing == Facing::Front ? AR_CAMERA_CONFIG_FACING_DIRECTION_FRONT : AR_CAMERA_CONFIG_FACING_DIRECTION_BACK);
        a_->ArCameraConfigList_create(session_, &list);
        a_->ArSession_getSupportedCameraConfigsWithFilter(session_, filter, list);
        std::int32_t n = 0;
        a_->ArCameraConfigList_getSize(session_, list, &n);
        for (std::int32_t i = 0; i < n; ++i) {
            ArCameraConfig* c = nullptr;
            a_->ArCameraConfig_create(session_, &c);
            a_->ArCameraConfigList_getItem(session_, list, i, c);
            std::int32_t iw = 0, ih = 0, tw = 0, th = 0, lo = 0, hi = 0;
            ArCameraConfigFacingDirection f = AR_CAMERA_CONFIG_FACING_DIRECTION_BACK;
            a_->ArCameraConfig_getImageDimensions(session_, c, &iw, &ih);
            a_->ArCameraConfig_getTextureDimensions(session_, c, &tw, &th);
            a_->ArCameraConfig_getFpsRange(session_, c, &lo, &hi);
            a_->ArCameraConfig_getFacingDirection(session_, c, &f);
            // ARCore answers stabilisation for the session's camera config, so each one is set while the session is new
            std::int32_t eis = 0;
            if (a_->ArSession_setCameraConfig(session_, c) == AR_SUCCESS) a_->ArSession_isImageStabilizationModeSupported(session_, AR_IMAGE_STABILIZATION_MODE_EIS, &eis);
            configs_.push_back({static_cast<std::uint32_t>(iw), static_cast<std::uint32_t>(ih), static_cast<std::uint32_t>(tw), static_cast<std::uint32_t>(th),
                                static_cast<std::uint32_t>(lo), static_cast<std::uint32_t>(hi), facing_from(f), eis != 0});
            handles_.push_back(c);
        }
        a_->ArCameraConfigList_destroy(list);
        a_->ArCameraConfigFilter_destroy(filter);
    }

    void apply_display(std::uint32_t rotation, std::uint32_t width, std::uint32_t height) {
        if (session_ == nullptr || width == 0 || height == 0) return;
        rotation &= 3u;
        if (applied_ && rotation == rotation_ && width == view_width_ && height == view_height_) return;
        applied_ = true;
        rotation_ = rotation;
        view_width_ = width;
        view_height_ = height;
        a_->ArSession_setDisplayGeometry(session_, static_cast<std::int32_t>(rotation), static_cast<std::int32_t>(width), static_cast<std::int32_t>(height));
    }

    // Without set_display the geometry follows the shell's display at every update: a rotation or a resize reaches ARCore before its next frame.
    void follow_display() {
        std::array<std::int32_t, 3> d{};
        if (!display_given_ && shell_.display(d) && d[1] > 0 && d[2] > 0)
            apply_display(static_cast<std::uint32_t>(d[0]), static_cast<std::uint32_t>(d[1]), static_cast<std::uint32_t>(d[2]));
    }

    // The camera starts once the permission is granted (the shell asks while it is not) and the activity is resumed.
    void start_camera(Frame& frame) {
        const std::int64_t now = platform::monotonic_ns();
        if (now < next_try_) return;
        const int permission = shell_.camera_permission();
        if (permission < 0) return;
        if (permission == 0) {
            if (!refused_) core::emit(core::Severity::Error, "ar", "the camera permission was refused: the session shows no camera until it is granted in the system settings");
            refused_ = true;
            frame.failure = TrackingFailure::CameraUnavailable;
            next_try_ = now + kRetryNs;
            return;
        }
        refused_ = false;
        follow_display();
        const ArStatus st = a_->ArSession_resume(session_);
        if (st != AR_SUCCESS) {
            core::emit(core::Severity::Warning, "ar", text("ArSession_resume", st));
            frame.failure = TrackingFailure::CameraUnavailable;
            next_try_ = now + kRetryNs;
            return;
        }
        camera_on_ = true;
        core::emit(core::Severity::Info, "ar", "the ARCore session resumed (" + std::to_string(view_width_) + "x" + std::to_string(view_height_) + " view)");
    }

    void stop_camera(std::string_view why) {
        settle_metadata();
        hardware_buffer_ = nullptr;
        release_image();
        release_buffers();
        if (!camera_on_) return;
        const ArStatus st = a_->ArSession_pause(session_);
        camera_on_ = false;
        core::emit(st == AR_SUCCESS ? core::Severity::Info : core::Severity::Warning, "ar", "the ARCore session paused: " + std::string(why) + (st == AR_SUCCESS ? "" : ", " + text("ArSession_pause", st)));
    }

    Pose read_pose() const {
        std::array<float, 7> raw{};
        a_->ArPose_getPoseRaw(session_, pose_, raw.data());
        return pose_from_raw(raw);
    }

    void write_pose(const Pose& p) {
        std::array<float, 7> raw{};
        raw_from_pose(p, raw);
        a_->ArPose_destroy(pose_);
        pose_ = nullptr;
        a_->ArPose_create(session_, raw.data(), &pose_);
    }

    Status read_anchor(std::uint64_t id, AnchorInfo& out) const {
        const auto it = anchors_.find(id);
        if (it == anchors_.end()) return Status::NotFound;
        a_->ArAnchor_getPose(session_, it->second.anchor, pose_);
        ArTrackingState state = AR_TRACKING_STATE_STOPPED;
        a_->ArAnchor_getTrackingState(session_, it->second.anchor, &state);
        out = {id, read_pose(), tracking_from(state), it->second.trackable};
        return Status::Ok;
    }

    void read_camera(Frame& frame) {
        ::ArCamera* camera = nullptr;
        a_->ArFrame_acquireCamera(session_, frame_, &camera);
        ArTrackingState state = AR_TRACKING_STATE_STOPPED;
        ArTrackingFailureReason reason = AR_TRACKING_FAILURE_REASON_NONE;
        a_->ArCamera_getTrackingState(session_, camera, &state);
        a_->ArCamera_getTrackingFailureReason(session_, camera, &reason);
        frame.tracking = tracking_from(state);
        frame.failure = failure_from(reason);
        physical_valid_ = false;
        if (sensor_reads_ && state == AR_TRACKING_STATE_TRACKING) {
            a_->ArCamera_getPose(session_, camera, pose_);
            physical_ = read_pose();
            physical_valid_ = true;
        }
        a_->ArCamera_getDisplayOrientedPose(session_, camera, pose_);
        frame.camera = read_pose();
        std::array<float, 16> gl{};
        a_->ArCamera_getProjectionMatrix(session_, camera, kNear, kFar, gl.data());
        frame.lens = lens_from_gl(gl);
        ArCameraIntrinsics* intrinsics = nullptr;
        a_->ArCameraIntrinsics_create(session_, &intrinsics);
        const auto read = [&](Intrinsics& in) {
            std::int32_t w = 0, h = 0;
            a_->ArCameraIntrinsics_getFocalLength(session_, intrinsics, &in.fx, &in.fy);
            a_->ArCameraIntrinsics_getPrincipalPoint(session_, intrinsics, &in.cx, &in.cy);
            a_->ArCameraIntrinsics_getImageDimensions(session_, intrinsics, &w, &h);
            in.width = static_cast<std::uint32_t>(w);
            in.height = static_cast<std::uint32_t>(h);
        };
        a_->ArCamera_getImageIntrinsics(session_, camera, intrinsics);
        read(frame.intrinsics);
        // the GPU image's, which the background's corners lie in (the reprojection check of the report)
        a_->ArCamera_getTextureIntrinsics(session_, camera, intrinsics);
        read(frame.texture_intrinsics);
        a_->ArCameraIntrinsics_destroy(intrinsics);
        a_->ArCamera_release(camera);
    }

    // The frame's CPU image, held until the next frame's or a pause; a frame without one (not yet available, exhausted, malformed) has none.
    void acquire_image(Frame& frame) {
        ArImage* image = nullptr;
        const ArStatus st = a_->ArFrame_acquireCameraImage(session_, frame_, &image);
        if (st != AR_SUCCESS) {
            if (image != nullptr) a_->ArImage_release(image);
            if (st != AR_ERROR_NOT_YET_AVAILABLE) image_problem(text("ArFrame_acquireCameraImage", st));
            return;
        }
        if (image == nullptr) return;
        ArImageFormat format = AR_IMAGE_FORMAT_INVALID;
        std::int32_t w = 0, h = 0, planes = 0, length = 0, row = 0, pixel = 0;
        const std::uint8_t* data = nullptr;
        a_->ArImage_getFormat(session_, image, &format);
        a_->ArImage_getWidth(session_, image, &w);
        a_->ArImage_getHeight(session_, image, &h);
        a_->ArImage_getNumberOfPlanes(session_, image, &planes);
        if (format == AR_IMAGE_FORMAT_YUV_420_888 && planes >= 1) {
            a_->ArImage_getPlaneData(session_, image, 0, &data, &length);
            a_->ArImage_getPlaneRowStride(session_, image, 0, &row);
            a_->ArImage_getPlanePixelStride(session_, image, 0, &pixel);
        }
        const bool sized = w > 0 && h > 0 && row >= w && pixel == 1 && data != nullptr &&
                           static_cast<std::int64_t>(length) >= static_cast<std::int64_t>(h - 1) * row + w;
        if (!sized) {
            a_->ArImage_release(image);
            image_problem("the camera image is not a YUV_420_888 image with a readable Y plane (format " + std::to_string(static_cast<int>(format)) + ", " + std::to_string(w) + "x" +
                          std::to_string(h) + ", row stride " + std::to_string(row) + ", pixel stride " + std::to_string(pixel) + ", " + std::to_string(length) + " bytes)");
            return;
        }
        image_ = image;
        view_ = {};
        view_.width = static_cast<std::uint32_t>(w);
        view_.height = static_cast<std::uint32_t>(h);
        view_.row_stride = static_cast<std::uint32_t>(row);
        view_.luminance = {data, static_cast<std::size_t>(length)};
        a_->ArImage_getTimestamp(session_, image, &view_.timestamp_ns);
        view_.intrinsics = scaled_intrinsics(frame.intrinsics, view_.width, view_.height);
        frame.intrinsics = view_.intrinsics;
    }

    void release_image() {
        if (image_ != nullptr) a_->ArImage_release(image_);
        image_ = nullptr;
        view_ = {};
    }

    // A frame's buffer is held from its first frame until the backend lets its buffers go, so a renderer may use it past the next update.
    struct HeldBuffer {
        void* buffer = nullptr;
        std::uint64_t number = 0, seen = 0;
        std::uint32_t width = 0, height = 0, format = 0;
    };
    HeldBuffer* hold_buffer(void* buffer) {
        ++updates_;
        for (HeldBuffer& h : held_)
            if (h.buffer == buffer) { h.seen = updates_; return &h; }
        if (held_.size() >= kMaxHeldBuffers) {
            auto oldest = std::min_element(held_.begin(), held_.end(), [](const HeldBuffer& a, const HeldBuffer& b) { return a.seen < b.seen; });
            a_->buffer_release(oldest->buffer);
            ++released_;
            held_.erase(oldest);
        }
        if (held_.empty()) held_.reserve(kMaxHeldBuffers);  // no reallocation while hardware_buffer_ points in
        HeldBuffer h;
        h.buffer = buffer;
        h.number = next_buffer_++;
        h.seen = updates_;
        a_->buffer_acquire(buffer);
        ++acquired_;
        a_->buffer_describe(buffer, &h.width, &h.height, &h.format);
        held_.push_back(h);
        return &held_.back();
    }

    void release_buffers() {
        hardware_buffer_ = nullptr;
        uv_valid_ = false;  // the next camera's frames ask the view's corners again
        if (held_.empty()) return;
        for (const HeldBuffer& h : held_) a_->buffer_release(h.buffer);
        released_ += held_.size();
        held_.clear();
        ++epoch_;
    }

    // The view's corners in the texture, asked again whenever ARCore says the display geometry changed.
    void refresh_uvs() {
        std::int32_t changed = 0;
        a_->ArFrame_getDisplayGeometryChanged(session_, frame_, &changed);
        if (changed == 0 && uv_valid_) return;
        const float corners[8] = {0, 0, 1, 0, 0, 1, 1, 1};
        a_->ArFrame_transformCoordinates2d(session_, frame_, AR_COORDINATES_2D_VIEW_NORMALIZED, 4, corners, AR_COORDINATES_2D_TEXTURE_NORMALIZED, uv_);
        uv_valid_ = true;
    }

    void place_background(Frame& frame) const {
        Background& b = frame.background;
        b = {};
        b.epoch = epoch_;
        if (hardware_buffer_ == nullptr) return;
        b.valid = true;
        b.width = hardware_buffer_->width;
        b.height = hardware_buffer_->height;
        b.format = hardware_buffer_->format;
        b.buffer = hardware_buffer_->number;
        for (int i = 0; i < 4; ++i) b.uv[i] = {uv_[2 * i], uv_[2 * i + 1]};
    }

    void image_problem(const std::string& what) {
        if (image_warned_) return;
        image_warned_ = true;
        core::emit(core::Severity::Warning, "ar", what + ": frames without a CPU image until it recovers");
    }

    void read_light(Frame& frame) {
        frame.light = {};
        if (config_.light != LightMode::AmbientIntensity) return;
        a_->ArFrame_getLightEstimate(session_, frame_, light_);
        ArLightEstimateState state = AR_LIGHT_ESTIMATE_STATE_NOT_VALID;
        a_->ArLightEstimate_getState(session_, light_, &state);
        if (state != AR_LIGHT_ESTIMATE_STATE_VALID) return;
        std::array<float, 4> correction{};
        frame.light.valid = true;
        a_->ArLightEstimate_getPixelIntensity(session_, light_, &frame.light.intensity);
        a_->ArLightEstimate_getColorCorrection(session_, light_, correction.data());
        frame.light.correction = {correction[0], correction[1], correction[2]};
    }

    // A plane keeps one id for the session: the backend holds the first reference it gets of each plane, the caller releases its own.
    std::uint64_t plane_id(ArTrackable* t) const {
        if (const auto it = ids_.find(t); it != ids_.end()) return it->second;
        ArTrackableList* list = nullptr;
        ArTrackable* held = nullptr;
        a_->ArTrackableList_create(session_, &list);
        a_->ArSession_getAllTrackables(session_, AR_TRACKABLE_PLANE, list);
        std::int32_t n = 0;
        a_->ArTrackableList_getSize(session_, list, &n);
        for (std::int32_t i = 0; i < n && held == nullptr; ++i) {
            ArTrackable* item = nullptr;
            a_->ArTrackableList_acquireItem(session_, list, i, &item);
            if (item == t) held = item;
            else a_->ArTrackable_release(item);
        }
        a_->ArTrackableList_destroy(list);
        if (held == nullptr) return 0;
        const std::uint64_t id = next_trackable_++;
        ids_.emplace(held, id);
        return id;
    }
    ArTrackable* plane_of(std::uint64_t id) const {
        for (const auto& [t, i] : ids_)
            if (i == id) return t;
        return nullptr;
    }

    void read_planes() {
        planes_.clear();
        ArTrackableList* list = nullptr;
        a_->ArTrackableList_create(session_, &list);
        a_->ArSession_getAllTrackables(session_, AR_TRACKABLE_PLANE, list);
        std::int32_t n = 0;
        a_->ArTrackableList_getSize(session_, list, &n);
        for (std::int32_t i = 0; i < n; ++i) {
            ArTrackable* t = nullptr;
            a_->ArTrackableList_acquireItem(session_, list, i, &t);
            const auto* plane = reinterpret_cast<const ArPlane*>(t);
            Plane p;
            const auto known = ids_.find(t);
            if (known != ids_.end()) {
                p.id = known->second;
            } else {
                p.id = next_trackable_++;
                ids_.emplace(t, p.id);
            }
            ArTrackingState state = AR_TRACKING_STATE_STOPPED;
            ArPlaneType type = AR_PLANE_HORIZONTAL_UPWARD_FACING;
            a_->ArTrackable_getTrackingState(session_, t, &state);
            a_->ArPlane_getType(session_, plane, &type);
            p.tracking = tracking_from(state);
            p.type = plane_type_from(type);
            ArPlane* subsumed = nullptr;
            a_->ArPlane_acquireSubsumedBy(session_, plane, &subsumed);
            if (subsumed != nullptr) {
                p.subsumed_by = plane_id(reinterpret_cast<ArTrackable*>(subsumed));
                a_->ArTrackable_release(reinterpret_cast<ArTrackable*>(subsumed));
            }
            a_->ArPlane_getCenterPose(session_, plane, pose_);
            p.center = read_pose();
            a_->ArPlane_getExtentX(session_, plane, &p.extent_x);
            a_->ArPlane_getExtentZ(session_, plane, &p.extent_z);
            std::int32_t floats = 0;
            a_->ArPlane_getPolygonSize(session_, plane, &floats);
            std::vector<float> xz(static_cast<std::size_t>(floats > 0 ? floats : 0));
            if (!xz.empty()) a_->ArPlane_getPolygon(session_, plane, xz.data());
            for (std::size_t k = 0; k + 1 < xz.size(); k += 2) p.polygon.push_back({xz[k], xz[k + 1]});
            if (known != ids_.end()) a_->ArTrackable_release(t);
            if (p.tracking != TrackingState::Stopped) planes_.push_back(std::move(p));
        }
        a_->ArTrackableList_destroy(list);
    }

    void read_points() {
        points_.clear();
        ArPointCloud* cloud = nullptr;
        if (a_->ArFrame_acquirePointCloud(session_, frame_, &cloud) != AR_SUCCESS || cloud == nullptr) return;
        std::int32_t n = 0;
        const float* data = nullptr;
        const std::int32_t* ids = nullptr;
        a_->ArPointCloud_getNumberOfPoints(session_, cloud, &n);
        a_->ArPointCloud_getData(session_, cloud, &data);
        a_->ArPointCloud_getPointIds(session_, cloud, &ids);
        for (std::int32_t i = 0; data != nullptr && i < n; ++i) {
            const float* v = data + 4 * i;
            points_.push_back({ids != nullptr ? static_cast<std::uint32_t>(ids[i]) : static_cast<std::uint32_t>(i), {v[0], v[1], v[2]}, v[3]});
        }
        a_->ArPointCloud_release(cloud);
    }

    // Every object of the session back to ARCore and every member to its state before configure.
    void release_all() {
        settle_metadata();
        release_image();
        release_buffers();
        if (session_ != nullptr && camera_on_) (void)a_->ArSession_pause(session_);
        for (auto& [id, entry] : anchors_) a_->ArAnchor_release(entry.anchor);
        for (auto& [t, id] : ids_) a_->ArTrackable_release(t);
        for (ArCameraConfig* c : handles_) a_->ArCameraConfig_destroy(c);
        if (light_ != nullptr) a_->ArLightEstimate_destroy(light_);
        if (pose_ != nullptr) a_->ArPose_destroy(pose_);
        if (frame_ != nullptr) a_->ArFrame_destroy(frame_);
        if (session_ != nullptr) a_->ArSession_destroy(session_);
        anchors_.clear();
        ids_.clear();
        handles_.clear();
        configs_.clear();
        planes_.clear();
        points_.clear();
        session_ = nullptr;
        frame_ = nullptr;
        pose_ = nullptr;
        light_ = nullptr;
        hardware_buffer_ = nullptr;
        camera_ = {};
        want_running_ = camera_on_ = refused_ = display_given_ = applied_ = image_warned_ = false;
        next_try_ = 0;
        rotation_ = view_width_ = view_height_ = 0;
        next_trackable_ = next_anchor_ = 1;
        uv_valid_ = false;
    }

    void destroy() {
        if (listening_) platform::set_suspend_listener(this, nullptr, nullptr);
        listening_ = false;
        const std::lock_guard guard(lock_);
        release_all();
    }

    const Api* a_;
    Shell& shell_;
    mutable std::mutex lock_;
    bool listening_ = false;
    SessionConfig config_{};
    ::ArSession* session_ = nullptr;
    ArFrame* frame_ = nullptr;
    mutable ArPose* pose_ = nullptr;
    ArLightEstimate* light_ = nullptr;
    HeldBuffer* hardware_buffer_ = nullptr;  // the last update's, in held_
    std::vector<HeldBuffer> held_;
    std::uint64_t acquired_ = 0, released_ = 0, next_buffer_ = 1, updates_ = 0;
    std::uint32_t epoch_ = 0;
    float uv_[8] = {};
    bool uv_valid_ = false;
    ArImage* image_ = nullptr;
    ImageView view_{};
    bool image_warned_ = false;
    std::vector<CameraConfig> configs_;
    std::vector<ArCameraConfig*> handles_;
    CameraConfig camera_{};
    bool sensor_reads_ = false, physical_valid_ = false;
    Pose physical_{};
    static constexpr std::size_t kResolved = 1024;  // frames a capture's writer may lag behind
    std::array<SensorValues, kResolved> resolved_{};
    ArImageMetadata* pending_metadata_ = nullptr;
    std::uint64_t pending_token_ = 0, last_token_ = 0;
    bool want_running_ = false, camera_on_ = false, refused_ = false, display_given_ = false, applied_ = false;
    std::int64_t next_try_ = 0;
    std::uint32_t rotation_ = 0, view_width_ = 0, view_height_ = 0;
    std::vector<Plane> planes_;
    std::vector<FeaturePoint> points_;
    mutable std::map<ArTrackable*, std::uint64_t> ids_;
    mutable std::uint64_t next_trackable_ = 1;
    std::map<std::uint64_t, AnchorEntry> anchors_;
    std::uint64_t next_anchor_ = 1;
};

}  // namespace

std::unique_ptr<Backend> make_session(const Api& api, Shell& shell) { return std::make_unique<ArCoreSession>(api, shell); }

}  // namespace jage::ar::arcore
