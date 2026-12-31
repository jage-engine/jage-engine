#pragma once
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core {

// The records of a command run with --progress (manual 02, "Progress records"): one JSON object per line, nothing else on that stream; the
// rate rule and what happens when the reader is gone are that section's.
class Progress {
public:
    using Clock = std::int64_t (*)() noexcept;  // nanoseconds; a test passes its own
    explicit Progress(bool on, std::FILE* out = stdout, Clock clock = nullptr) noexcept;
    [[nodiscard]] bool on() const noexcept { return on_; }
    // false once the reader is gone: the command stops at that point and refuses
    bool step(std::string_view step, std::uint64_t done, std::uint64_t total);
    // `subsystem`: whose line it is in the owner's log (device for an app's); empty: the operation's group
    bool output(std::string_view line, std::string_view subsystem = {});
    // A line for a person: printed without the flag, an output record per line with it.
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    void print(const char* format, ...);
    [[nodiscard]] const std::string& last_line() const noexcept { return last_line_; }  // of print, what a command's last record says
    [[nodiscard]] bool reader_gone() const noexcept { const std::lock_guard lock(mutex_); return gone_; }
    // The last record; each returns `code`, the exit code the command has without the flag.
    int succeed(const json::Value& result, int code = 0);
    int refuse(std::string_view sentence, int code = 1, const json::Value& result = {});  // `result`: what a program needs to go on, null without it
    [[nodiscard]] double seconds() const noexcept;
    [[nodiscard]] static bool progress_requested(std::span<const std::string_view> args) noexcept;  // --progress among them
private:
    bool write(const json::Value& record);  // with the mutex held: a worker's step and a stage's end meet here
    mutable std::mutex mutex_;
    bool on_;
    bool gone_ = false;
    std::FILE* out_;
    Clock clock_;
    std::int64_t started_ns_ = 0, written_ns_ = 0;
    std::string step_, last_line_;
    bool any_step_ = false;
};

// While one lives, the newest core::Work of the process goes out as step records, and a reader that is gone cancels what can be cancelled.
class WorkRecords {
public:
    explicit WorkRecords(Progress& progress);
    ~WorkRecords();
    WorkRecords(const WorkRecords&) = delete;
    WorkRecords& operator=(const WorkRecords&) = delete;
};

}  // namespace jage::core

JAGE_FP_STRICT_END
