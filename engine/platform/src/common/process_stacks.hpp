#pragma once
// The stacks of a child its watch ends, taken while it still stands (manual 04, "Stacks of a child that stands").
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/platform_lacks.hpp"
#include "jage/platform/process.hpp"

#if !defined(JAGE_PLATFORM_LACKS_SIGNALS) && defined(__linux__) && !defined(__ANDROID__) && (defined(__x86_64__) || defined(__aarch64__))
#define JAGE_STACK_REQUESTS 1
#else
#define JAGE_STACK_REQUESTS 0
#endif

namespace jage::platform::detail {

inline constexpr std::size_t kStacksTextBytes = std::size_t{4} << 20;
inline constexpr std::uint64_t kStacksDumpBytes = std::uint64_t{64} << 20;
inline constexpr std::size_t kStackFrames = 64;

struct ThreadStack {
    std::uint64_t id = 0;
    std::string name, state;          // what the system says the thread does, empty when it does not say
    std::vector<std::string> frames;  // innermost first
};
struct ProcessStacks {
    std::vector<ThreadStack> threads;
    std::string text;   // a system tool's own text in place of `threads`
    std::string dump;   // the dump written beside the text
    std::string error;  // what is missing and why
};

// Each system's own part. `pid` is a child of this process, still there and not reaped; `handle` is Windows' process handle, `file` the text's path.
[[nodiscard]] ProcessStacks read_process_stacks(std::uint32_t pid, std::intptr_t handle, const std::string& file);
[[nodiscard]] std::string stacks_text(std::uint32_t pid, const ProcessStacks& stacks);
// Before the watch ends its child: the text at watch.stacks_file, what was written and what is missing in `out`; nothing without that path.
void keep_stacks(std::uint32_t pid, std::intptr_t handle, const ProcessWatch& watch, ProcessResult& out);

// What set_child_deadline said: when the children of this process are ended (0: never) and where their stacks go.
struct ChildDeadline {
    std::int64_t at_ns = 0;
    std::string stacks_file;
    void (*ended)(std::string_view command, const ProcessResult& result) = nullptr;
};
[[nodiscard]] const ChildDeadline& child_deadline() noexcept;
inline std::int64_t end_at(ProcessLimits limits) noexcept {
    const auto outer = child_deadline().at_ns;
    return limits.deadline_ns && (!outer || limits.deadline_ns < outer) ? limits.deadline_ns : outer;
}

inline void capture(std::string& stream, std::string_view bytes, std::size_t tail) {
    if (tail && bytes.size() >= tail) {
        stream.assign(bytes.substr(bytes.size() - tail));
        return;
    }
    if (tail && stream.size() > tail - bytes.size()) stream.erase(0, stream.size() - (tail - bytes.size()));
    stream.append(bytes);
}

// A run that was ended at the deadline reaches its listener; nothing for every other run.
void tell_child_deadline(std::string_view program, std::span<const std::string_view> args, const ProcessResult& out);

// The build id of a program or library as a crash record names it; empty for a file without one.
[[nodiscard]] std::string symbol_file_id(const std::string& path);

#if JAGE_STACK_REQUESTS
// The child's side: with JAGE_STACKS_FILE set, a thread that gets the request's signal appends "<thread id> <addresses>" to that file.
void answer_stack_requests() noexcept;
[[nodiscard]] int stack_request_signal() noexcept;
#endif

}  // namespace jage::platform::detail
