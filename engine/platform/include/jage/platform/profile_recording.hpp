#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/profile_stream.hpp"
#include "jage/platform/thread.hpp"

namespace jage::platform {

enum class RecordingEnd : std::int64_t { Running, Complete, Cancelled, Failed, Interrupted, Limit, WriteError };

struct WindowSpan {
    std::int64_t start, end;
    bool stopped;
};

struct Recording {
    std::int64_t origin = 0, wall = 0;
    RecordingEnd result = RecordingEnd::Interrupted;
    std::vector<core::TracePacket> rows;
    std::vector<WindowSpan> window;
    std::int64_t first_picture = 0;
    void index_window();
    [[nodiscard]] std::int64_t stood_still(std::int64_t from, std::int64_t to) const noexcept;
};

struct StepChange {
    std::string name;
    std::int64_t before = -1, after = -1;
};
struct ProfileComparison {
    bool valid = false, slower = false;
    std::vector<StepChange> steps;
    [[nodiscard]] const char* verdict() const noexcept { return !valid ? "incomplete" : slower ? "regressed" : "pass"; }
};
[[nodiscard]] ProfileComparison compare_recordings(const Recording& baseline, const Recording& current, std::int64_t allowed_ns = 0);

inline constexpr std::uint64_t kRecordingCacheBytes = 500'000'000;
inline constexpr std::uint64_t kRecordingLimit = 128ull << 20;
[[nodiscard]] bool save_recording(std::string_view path, const Recording& data);
[[nodiscard]] bool read_recording(std::string_view path, Recording& out, std::string& error);
[[nodiscard]] std::vector<std::string> play_recordings(std::string_view project);

// Keep the newest request of each kind. The sampler owns no editor or game objects.
enum class MemorySample { Areas, FirstPicture, Counters };
void request_memory_sample(MemorySample kind, core::Nanoseconds stamp, void (*sample)(core::Nanoseconds));

namespace detail { struct RecorderTest; }

class ProfileRecorder {
public:
    ProfileRecorder() = default;
    ~ProfileRecorder();
    ProfileRecorder(const ProfileRecorder&) = delete;
    ProfileRecorder& operator=(const ProfileRecorder&) = delete;
    // Control calls belong to the owning thread. A token opens the script process sidecar.
    [[nodiscard]] bool start(std::string_view project, bool play, std::string_view child_token = {}, std::uint64_t limit = kRecordingLimit);
    [[nodiscard]] bool recording_play() const noexcept { return busy() && play_; }
    void finish(RecordingEnd reason = RecordingEnd::Complete) noexcept;
    [[nodiscard]] bool start_script(std::string_view project) {
        if (!start(project, false)) return false;
        script_ = true;
        return true;
    }
    void end_session(bool scripts_only = false) noexcept;
    void end_start() noexcept;
    [[nodiscard]] bool busy() const noexcept { return running_.load(std::memory_order_acquire); }
    [[nodiscard]] RecordingEnd result() const noexcept { return result_.load(std::memory_order_acquire); }
    [[nodiscard]] std::string_view token() const noexcept { return token_; }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] std::uint64_t lost() const noexcept { return lost_.load(std::memory_order_relaxed); }
private:
    friend struct detail::RecorderTest;
    friend ProfileRecorder& play_recorder();
    explicit ProfileRecorder(bool permanent) : permanent_(permanent) {}
    bool start_with(std::string_view project, bool play, std::string_view child_token, std::uint64_t limit, decltype(&start_thread_with_stack) launch);
    RecordingEnd write(std::string project, bool child, std::uint64_t limit);
    const bool permanent_ = false;
    bool play_ = false, script_ = false;
    ThreadHandle thread_;
    std::string token_, path_;
    std::atomic<bool> running_{false};
    std::atomic<RecordingEnd> result_{RecordingEnd::Complete}, request_{RecordingEnd::Running};
    std::atomic<std::int64_t> until_{0};
    std::atomic<std::uint64_t> lost_{0};
    std::int64_t origin_ = 0, wall_ = 0, offset_ = 0;
};

ProfileRecorder& play_recorder();

}  // namespace jage::platform
