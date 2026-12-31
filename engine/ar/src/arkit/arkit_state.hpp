#pragma once
// Pure-C++ state machine for ArKitSession (manual 40, "The ARKit backend"): mailbox, BufferStats, lifecycle, exposure cap, relocalization, sensor gating.
#include <atomic>
#include <cstdint>

#include "arkit_translate.hpp"
#include "jage/ar/ar.hpp"

namespace jage::ar::arkit {

enum class PermissionState : std::uint8_t { Unknown = 0, NotDetermined = 1, Authorized = 2, Denied = 3 };
enum class RunAction : std::uint8_t { None = 0, Run = 1, RunResetTracking = 2, Pause = 3 };

struct FrameToken {
    std::uint64_t token = 0;
    std::int64_t timestamp_ns = 0;
    bool tracking = false;
    bool relocalizing = false;
};

struct ExposureDecision {
    bool should_apply = false;
    std::int64_t target_ns = 0;
};

inline constexpr std::int64_t kDefaultRelocalizeBudgetNs = 5000000000LL;

// Process-wide single-shot permission gate shared across Session::open() retries while Pending.
[[nodiscard]] Status check_permission_gated(PermissionState perm, std::atomic<bool>& prompt_inflight, bool& should_request_prompt) noexcept;

class ArKitState {
public:
    void on_configure(const SessionConfig& config) noexcept;

    // Single-slot frame mailbox; returns previously unconsumed token id (0 if empty).
    [[nodiscard]] std::uint64_t push_mailbox(const FrameToken& incoming) noexcept;
    // Promotes latest mailbox frame into active slot if timestamp is newer; updates BufferStats.
    [[nodiscard]] bool promote_mailbox(std::uint64_t& out_released_active, FrameToken& out_active) noexcept;
    // Releases active and mailbox frames, increments epoch, updates BufferStats (held -> 0).
    void release_all_frames(std::uint64_t& out_released_active, std::uint64_t& out_released_mailbox) noexcept;
    [[nodiscard]] BufferStats buffer_stats() const noexcept { return buffers_; }
    [[nodiscard]] bool has_active_frame() const noexcept { return active_.token != 0; }
    [[nodiscard]] std::uint64_t active_token() const noexcept { return active_.token; }
    [[nodiscard]] std::uint32_t epoch() const noexcept { return buffers_.epoch; }

    // Lifecycle, suspend, and interruption state reconciliation.
    [[nodiscard]] RunAction on_resume(bool app_suspended) noexcept;
    [[nodiscard]] RunAction on_pause() noexcept;
    [[nodiscard]] RunAction on_suspend(bool suspended) noexcept;
    [[nodiscard]] RunAction reconcile_update(bool app_suspended) noexcept;
    void on_interruption_began() noexcept;
    void on_interruption_ended() noexcept;
    void on_error(ArKitErrorCode code) noexcept;
    void on_set_camera() noexcept;
    [[nodiscard]] bool on_set_focus(FocusMode mode) noexcept;
    void on_set_max_exposure(std::int64_t ns) noexcept;
    void on_close() noexcept;

    // Relocalization budget tracked strictly in int64 monotonic nanoseconds (precision_policy.py clean).
    [[nodiscard]] bool step_relocalization(bool is_relocalizing, std::int64_t now_ns, std::int64_t budget_ns = kDefaultRelocalizeBudgetNs) noexcept;

    // Exposure-cap apply/verify decision and telemetry updates.
    [[nodiscard]] ExposureDecision evaluate_exposure_cap(bool has_device, std::uint64_t active_format_id, std::int64_t live_max_duration_ns,
                                                         std::int64_t min_ns, std::int64_t max_ns) noexcept;
    void note_exposure_applied(std::uint64_t active_format_id, std::int64_t applied_ns, std::int64_t min_ns, std::int64_t max_ns) noexcept;
    void note_frame_telemetry(std::int64_t last_exposure_ns, float iso, float max_iso, float exposure_offset) noexcept;
    [[nodiscard]] CameraExposure camera_exposure() const noexcept { return exposure_; }

    // Display-change detection for inter-frame refresh when no new camera image arrived.
    [[nodiscard]] bool note_display(std::uint32_t rotation, std::uint32_t width, std::uint32_t height) noexcept;

    // Sensor caching and sensor_reads_ gating (update() leaves frame.sensor empty while updating last_exposure_ns).
    void set_sensor_reads(bool on) noexcept { sensor_reads_ = on; }
    [[nodiscard]] bool sensor_reads() const noexcept { return sensor_reads_; }
    void cache_sensor(const Pose& physical, bool is_tracking, double exposure_seconds) noexcept;
    void read_sensor(Frame& frame) const noexcept;
    void read_sensor_pose(Frame& frame) const noexcept;

    [[nodiscard]] bool want_running() const noexcept { return want_running_; }
    [[nodiscard]] bool camera_on() const noexcept { return camera_on_; }
    [[nodiscard]] bool interrupted() const noexcept { return interrupted_; }
    [[nodiscard]] bool failed() const noexcept { return failed_; }
    [[nodiscard]] TrackingFailure error_failure() const noexcept { return error_failure_; }
    [[nodiscard]] bool reset_on_resume() const noexcept { return reset_on_resume_; }
    [[nodiscard]] bool resume_on_foreground() const noexcept { return resume_on_foreground_; }
    [[nodiscard]] bool exposure_dirty() const noexcept { return exposure_dirty_; }
    [[nodiscard]] FocusMode requested_focus() const noexcept { return requested_focus_; }
    [[nodiscard]] std::int64_t requested_max_exposure_ns() const noexcept { return requested_max_exposure_ns_; }

private:
    bool want_running_ = false;
    bool camera_on_ = false;
    bool interrupted_ = false;
    bool failed_ = false;
    bool reset_on_resume_ = false;
    TrackingFailure error_failure_ = TrackingFailure::None;
    bool resume_on_foreground_ = false;
    bool exposure_dirty_ = true;
    bool sensor_reads_ = false;
    FocusMode requested_focus_ = FocusMode::Auto;
    std::int64_t requested_max_exposure_ns_ = 0;
    std::int64_t expected_clamped_ns_ = 0;
    std::uint64_t last_format_id_ = 0;
    std::int64_t relocalizing_since_ns_ = -1;
    std::uint32_t last_rotation_ = 0;
    std::uint32_t last_view_w_ = 0;
    std::uint32_t last_view_h_ = 0;
    bool display_seen_ = false;
    FrameToken active_{};
    FrameToken latest_{};
    BufferStats buffers_{};
    CameraSensor cached_sensor_{};
    CameraExposure exposure_{};
};

}  // namespace jage::ar::arkit
