// Pure-C++ state machine for ArKitSession (manual 40, "The ARKit backend").
#include "arkit_state.hpp"

#include "arkit_translate.hpp"

namespace jage::ar::arkit {

Status check_permission_gated(PermissionState perm, std::atomic<bool>& prompt_inflight, bool& should_request_prompt) noexcept {
    should_request_prompt = false;
    switch (perm) {
    case PermissionState::Authorized:
        prompt_inflight.store(false, std::memory_order_release);
        return Status::Ok;
    case PermissionState::NotDetermined: {
        bool expected = false;
        if (prompt_inflight.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            should_request_prompt = true;
        }
        return Status::Pending;
    }
    case PermissionState::Denied:
    case PermissionState::Unknown:
        prompt_inflight.store(false, std::memory_order_release);
        return Status::Unsupported;
    }
    prompt_inflight.store(false, std::memory_order_release);
    return Status::Unsupported;
}

void ArKitState::on_configure(const SessionConfig& config) noexcept {
    requested_focus_ = config.focus;
    requested_max_exposure_ns_ = config.max_exposure_ns > 0 ? config.max_exposure_ns : 0;
    exposure_dirty_ = true;
    last_format_id_ = 0;
    expected_clamped_ns_ = 0;
    relocalizing_since_ns_ = -1;
    failed_ = false;
    reset_on_resume_ = false;
    error_failure_ = TrackingFailure::None;
    exposure_ = {};
    exposure_.requested_max_ns = requested_max_exposure_ns_;
}

std::uint64_t ArKitState::push_mailbox(const FrameToken& incoming) noexcept {
    const std::uint64_t dropped = latest_.token;
    latest_ = incoming;
    return dropped;
}

bool ArKitState::promote_mailbox(std::uint64_t& out_released_active, FrameToken& out_active) noexcept {
    out_released_active = 0;
    if (latest_.token == 0) {
        out_active = active_;
        return false;
    }
    if (active_.token != 0 && latest_.timestamp_ns == active_.timestamp_ns) {
        latest_ = {};
        out_active = active_;
        return false;
    }
    if (active_.token != 0) {
        out_released_active = active_.token;
        if (buffers_.held > 0) --buffers_.held;
        ++buffers_.released;
    }
    active_ = latest_;
    latest_ = {};
    ++buffers_.acquired;
    ++buffers_.held;
    out_active = active_;
    return true;
}

void ArKitState::release_all_frames(std::uint64_t& out_released_active, std::uint64_t& out_released_mailbox) noexcept {
    out_released_active = active_.token;
    out_released_mailbox = latest_.token;
    if (active_.token != 0) {
        if (buffers_.held > 0) --buffers_.held;
        ++buffers_.released;
    }
    active_ = {};
    latest_ = {};
    ++buffers_.epoch;
}

RunAction ArKitState::on_resume(bool app_suspended) noexcept {
    want_running_ = true;
    exposure_dirty_ = true;
    last_format_id_ = 0;
    failed_ = false;
    error_failure_ = TrackingFailure::None;
    if (app_suspended) {
        resume_on_foreground_ = true;
        return RunAction::None;
    }
    resume_on_foreground_ = false;
    interrupted_ = false;
    camera_on_ = true;
    const RunAction act = reset_on_resume_ ? RunAction::RunResetTracking : RunAction::Run;
    reset_on_resume_ = false;
    return act;
}

RunAction ArKitState::on_pause() noexcept {
    want_running_ = false;
    resume_on_foreground_ = false;
    interrupted_ = false;
    failed_ = false;
    error_failure_ = TrackingFailure::None;
    relocalizing_since_ns_ = -1;
    if (!camera_on_) return RunAction::None;
    camera_on_ = false;
    return RunAction::Pause;
}

RunAction ArKitState::on_suspend(bool suspended) noexcept {
    if (suspended) {
        resume_on_foreground_ = want_running_;
        relocalizing_since_ns_ = -1;
        failed_ = false;
        error_failure_ = TrackingFailure::None;
        if (!camera_on_) return RunAction::None;
        interrupted_ = false;
        camera_on_ = false;
        return RunAction::Pause;
    }
    if (resume_on_foreground_ && want_running_ && !camera_on_ && !failed_) {
        resume_on_foreground_ = false;
        interrupted_ = false;
        camera_on_ = true;
        exposure_dirty_ = true;
        last_format_id_ = 0;
        const RunAction act = reset_on_resume_ ? RunAction::RunResetTracking : RunAction::Run;
        reset_on_resume_ = false;
        return act;
    }
    return RunAction::None;
}

RunAction ArKitState::reconcile_update(bool app_suspended) noexcept {
    if (app_suspended) {
        resume_on_foreground_ = want_running_;
        if (!camera_on_) return RunAction::None;
        interrupted_ = false;
        camera_on_ = false;
        return RunAction::Pause;
    }
    if (failed_) return RunAction::None;
    if (want_running_ && !camera_on_) {
        resume_on_foreground_ = false;
        interrupted_ = false;
        camera_on_ = true;
        exposure_dirty_ = true;
        last_format_id_ = 0;
        const RunAction act = reset_on_resume_ ? RunAction::RunResetTracking : RunAction::Run;
        reset_on_resume_ = false;
        return act;
    }
    return RunAction::None;
}

void ArKitState::on_interruption_began() noexcept {
    interrupted_ = true;
    relocalizing_since_ns_ = -1;
}

void ArKitState::on_interruption_ended() noexcept {
    interrupted_ = false;
    exposure_dirty_ = true;
    last_format_id_ = 0;
}

void ArKitState::on_error(ArKitErrorCode code) noexcept {
    camera_on_ = false;
    interrupted_ = false;
    failed_ = true;
    relocalizing_since_ns_ = -1;
    error_failure_ = (code == ArKitErrorCode::CameraUnauthorized || code == ArKitErrorCode::SensorUnavailable)
                         ? TrackingFailure::CameraUnavailable
                         : TrackingFailure::BadState;
    reset_on_resume_ = (code == ArKitErrorCode::WorldTrackingFailed);
}

void ArKitState::on_set_camera() noexcept {
    exposure_dirty_ = true;
    last_format_id_ = 0;
}

bool ArKitState::on_set_focus(FocusMode mode) noexcept {
    requested_focus_ = mode;
    exposure_dirty_ = true;
    return camera_on_;
}

void ArKitState::on_set_max_exposure(std::int64_t ns) noexcept {
    requested_max_exposure_ns_ = ns > 0 ? ns : 0;
    exposure_.requested_max_ns = requested_max_exposure_ns_;
    exposure_dirty_ = true;
}

void ArKitState::on_close() noexcept {
    want_running_ = false;
    camera_on_ = false;
    interrupted_ = false;
    failed_ = false;
    reset_on_resume_ = false;
    error_failure_ = TrackingFailure::None;
    resume_on_foreground_ = false;
    relocalizing_since_ns_ = -1;
}

bool ArKitState::step_relocalization(bool is_relocalizing, std::int64_t now_ns, std::int64_t budget_ns) noexcept {
    if (!is_relocalizing) {
        relocalizing_since_ns_ = -1;
        return false;
    }
    if (relocalizing_since_ns_ < 0) {
        relocalizing_since_ns_ = now_ns;
        return false;
    }
    if (now_ns - relocalizing_since_ns_ >= budget_ns) {
        relocalizing_since_ns_ = -1;
        exposure_dirty_ = true;
        last_format_id_ = 0;
        return true;
    }
    return false;
}

ExposureDecision ArKitState::evaluate_exposure_cap(bool has_device, std::uint64_t active_format_id, std::int64_t live_max_duration_ns,
                                                   std::int64_t min_ns, std::int64_t max_ns) noexcept {
    exposure_.requested_max_ns = requested_max_exposure_ns_;
    if (!has_device) {
        exposure_.cap_supported = false;
        exposure_.applied_max_ns = 0;
        exposure_.min_ns = 0;
        exposure_.max_ns = 0;
        exposure_dirty_ = false;
        return {false, 0};
    }
    const std::int64_t target = clamp_exposure_ns(requested_max_exposure_ns_, min_ns, max_ns);
    const bool format_changed = active_format_id != last_format_id_;
    const bool drifted = requested_max_exposure_ns_ > 0 && live_max_duration_ns != expected_clamped_ns_;
    if (exposure_dirty_ || format_changed || drifted) return {true, target};
    return {false, target};
}

void ArKitState::note_exposure_applied(std::uint64_t active_format_id, std::int64_t applied_ns, std::int64_t min_ns, std::int64_t max_ns) noexcept {
    last_format_id_ = active_format_id;
    expected_clamped_ns_ = applied_ns;
    exposure_dirty_ = false;
    exposure_.cap_supported = true;
    exposure_.requested_max_ns = requested_max_exposure_ns_;
    exposure_.applied_max_ns = applied_ns;
    exposure_.min_ns = min_ns;
    exposure_.max_ns = max_ns;
}

void ArKitState::note_frame_telemetry(std::int64_t last_exposure_ns, float iso, float max_iso, float exposure_offset) noexcept {
    exposure_.last_exposure_ns = last_exposure_ns;
    exposure_.iso = iso;
    exposure_.max_iso = max_iso;
    exposure_.exposure_offset = exposure_offset;
}

bool ArKitState::note_display(std::uint32_t rotation, std::uint32_t width, std::uint32_t height) noexcept {
    const bool changed = !display_seen_ || rotation != last_rotation_ || width != last_view_w_ || height != last_view_h_;
    display_seen_ = true;
    last_rotation_ = rotation;
    last_view_w_ = width;
    last_view_h_ = height;
    return changed;
}

void ArKitState::cache_sensor(const Pose& physical, bool is_tracking, double exposure_seconds) noexcept {
    cached_sensor_ = {};
    if (is_tracking) {
        cached_sensor_.physical = physical;
        cached_sensor_.present |= kSensorPose;
    }
    std::int64_t exp_ns = 0;
    if (translate_exposure_ns(exposure_seconds, exp_ns)) {
        cached_sensor_.exposure_ns = exp_ns;
        cached_sensor_.present |= kSensorExposure;
    }
    exposure_.last_exposure_ns = cached_sensor_.exposure_ns;
}

void ArKitState::read_sensor(Frame& frame) const noexcept {
    frame.sensor = sensor_reads_ ? cached_sensor_ : CameraSensor{};
}

void ArKitState::read_sensor_pose(Frame& frame) const noexcept {
    frame.sensor = {};
    if (!sensor_reads_ || (cached_sensor_.present & kSensorPose) == 0) return;
    frame.sensor.present = kSensorPose;
    frame.sensor.physical = cached_sensor_.physical;
}

}  // namespace jage::ar::arkit
