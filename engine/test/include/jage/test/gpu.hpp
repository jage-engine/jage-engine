#pragma once
#include <cstdint>
#include <functional>
#include <source_location>
#include <string_view>

namespace jage::test {

// What one run of GPU work left behind: the command buffers the GPU failed, and how many of them named the GPU's own recovery (a hang that other work caused).
struct GpuRun {
    std::uint64_t errors = 0;
    std::uint64_t recovery = 0;
};

struct GpuVerdict {
    bool failed = false;
    bool retried = false;
    GpuRun first;
    GpuRun second;
};

// A run without failures passes. A run whose every failed buffer names the GPU's recovery runs once more; a second failure, and any failure of another kind, fails.
[[nodiscard]] GpuVerdict judge_gpu(const std::function<GpuRun()>& run, const std::function<void(std::string_view)>& print);

// The checking form: `run` does the work (and its own checks) and returns what the GPU counted.
void expect_clean_gpu(const std::function<GpuRun()>& run, std::source_location where = std::source_location::current());

}  // namespace jage::test
