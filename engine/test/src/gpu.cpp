#include "jage/test/gpu.hpp"

#include <cstdio>
#include <string>

#include "jage/test/test.hpp"

namespace jage::test {

GpuVerdict judge_gpu(const std::function<GpuRun()>& run, const std::function<void(std::string_view)>& print) {
    GpuVerdict v;
    v.first = run();
    if (v.first.errors == 0) return v;
    const std::string counts = std::to_string(v.first.errors) + " command buffers failed, " + std::to_string(v.first.recovery) + " of them by the GPU's own recovery";
    if (v.first.recovery != v.first.errors) {
        print("gpu: " + counts + ": some failed for another reason");
        v.failed = true;
        return v;
    }
    print("gpu: " + counts + " (a hang that other work on the GPU caused): the work runs once more");
    v.retried = true;
    v.second = run();
    v.failed = v.second.errors != 0;
    if (v.failed) print("gpu: " + std::to_string(v.second.errors) + " command buffers failed on the second run too");
    return v;
}

void expect_clean_gpu(const std::function<GpuRun()>& run, std::source_location where) {
    const GpuVerdict v = judge_gpu(run, [](std::string_view line) { std::printf("    %.*s\n", static_cast<int>(line.size()), line.data()); });
    if (v.failed) check(false, "the GPU failed command buffers of the work", where);
}

}  // namespace jage::test
