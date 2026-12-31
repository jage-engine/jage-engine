#pragma once
#include <cstdint>
#include <string_view>

namespace jage::platform {

// A log nobody waits for: `add` hands a line over, one thread of the log writes the lines in that order (manual 04, "Log files").
class LogFile {
public:
    LogFile() = default;
    ~LogFile();
    LogFile(const LogFile&) = delete;
    LogFile& operator=(const LogFile&) = delete;
    // Appends to `path`; without a thread of its own, and from the process's end on, the caller of `add` writes.
    [[nodiscard]] bool open(std::string_view path);
    void add(std::string_view line) noexcept;  // from any thread, the line with its newline; dropped when nothing is open
    // The calling thread writes what is left; false when another thread's write in progress took longer than the bound.
    bool finish(std::int64_t bound_ns) noexcept;
    void close() noexcept;  // once every line is written; no other thread adds one meanwhile
    [[nodiscard]] bool is_open() const noexcept { return state_ != nullptr; }

    struct State;

private:
    State* state_ = nullptr;
};

// How long an end of the process waits for a write in progress before it leaves the rest out.
inline constexpr std::int64_t kLogEndNs = 2'000'000'000;
// `finish` for every open log of this process, without a lock or the heap, so a signal handler may call it.
void finish_logs(std::int64_t bound_ns = kLogEndNs) noexcept;

namespace detail {
[[nodiscard]] bool logs_open() noexcept;
// The crash handler writes the open logs' rest also where no crash record is armed; `on` with the first log, off with the last.
void crash_watch_logs(bool on) noexcept;
}  // namespace detail

}  // namespace jage::platform
