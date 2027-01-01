#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

namespace jage::rhi {

// A stretch of GPU work in nanoseconds on the clock of Device::resolve_timestamps.
struct GpuRun { std::int64_t begin = 0, end = 0; };

// Sorts the runs and joins those that touch or overlap; one that ends before it begins goes.
inline void merge_runs(std::vector<GpuRun>& runs) {
    std::erase_if(runs, [](const GpuRun& r) { return r.end <= r.begin; });
    std::sort(runs.begin(), runs.end(), [](const GpuRun& a, const GpuRun& b) { return a.begin < b.begin; });
    std::size_t n = 0;
    for (const GpuRun& r : runs) {
        if (n != 0 && r.begin <= runs[n - 1].end) runs[n - 1].end = std::max(runs[n - 1].end, r.end);
        else runs[n++] = r;
    }
    runs.resize(n);
}

// The length of merged runs, and the time that lies in both of two merged lists.
[[nodiscard]] inline std::uint64_t runs_ns(std::span<const GpuRun> merged) noexcept {
    std::uint64_t ns = 0;
    for (const GpuRun& r : merged) ns += static_cast<std::uint64_t>(r.end - r.begin);
    return ns;
}
[[nodiscard]] inline std::uint64_t shared_ns(std::span<const GpuRun> a, std::span<const GpuRun> b) noexcept {
    std::uint64_t ns = 0;
    for (std::size_t i = 0, k = 0; i < a.size() && k < b.size();) {
        const std::int64_t from = std::max(a[i].begin, b[k].begin), to = std::min(a[i].end, b[k].end);
        if (to > from) ns += static_cast<std::uint64_t>(to - from);
        if (a[i].end < b[k].end) ++i; else ++k;
    }
    return ns;
}

// The GPU's runs per device frame. A moment in which two frames run counts for the earlier one alone, so the times of all
// frames together are never longer than the time that passed (manual 08, "Frame GPU span"). Any thread.
class FrameRuns {
public:
    static constexpr std::uint64_t kReadable = 8;                // frames back that answer
    static constexpr std::uint64_t kBeside = 4;                  // frames before one that can still run beside it: more than are in flight
    static constexpr std::uint64_t kKept = kReadable + kBeside;

    // A submission of `frame` goes to the GPU; its `end` follows from any thread, with an empty run when nothing is known of it.
    void begin(std::uint64_t frame) {
        const std::lock_guard lock(mutex_);
        Slot& s = slots_[frame % kKept];
        if (s.frame != frame) { s.frame = frame; s.runs.clear(); s.pending = 0; }
        ++s.pending;
        newest_ = std::max(newest_, frame);
    }
    void end(std::uint64_t frame, GpuRun run) {
        const std::lock_guard lock(mutex_);
        Slot& s = slots_[frame % kKept];
        if (s.frame != frame) return;
        if (run.end > run.begin) s.runs.push_back(run);
        if (s.pending > 0) --s.pending;
    }
    [[nodiscard]] bool empty(std::uint64_t frame) const {
        const std::lock_guard lock(mutex_);
        const Slot& s = slots_[frame % kKept];
        return s.frame != frame || (s.pending == 0 && s.runs.empty());
    }
    // The frame's own time, at least 1 ns; false while the frame or one before it still runs, and for a frame without runs.
    [[nodiscard]] bool time(std::uint64_t frame, std::uint64_t& ns) const {
        ns = 0;
        const std::lock_guard lock(mutex_);
        const Slot& s = slots_[frame % kKept];
        if (s.frame != frame || s.pending != 0 || s.runs.empty() || frame + kReadable <= newest_) return false;
        std::vector<GpuRun> before, mine = s.runs;
        if (!earlier_locked(frame, before)) return false;
        merge_runs(mine);
        ns = std::max<std::uint64_t>(1, runs_ns(mine) - shared_ns(mine, before));
        return true;
    }
    // The merged runs of the frames before `frame`; false while one of them still runs.
    [[nodiscard]] bool earlier(std::uint64_t frame, std::vector<GpuRun>& merged) const {
        const std::lock_guard lock(mutex_);
        return earlier_locked(frame, merged);
    }

private:
    struct Slot { std::uint64_t frame = ~std::uint64_t{0}; std::vector<GpuRun> runs; std::uint32_t pending = 0; };
    [[nodiscard]] bool earlier_locked(std::uint64_t frame, std::vector<GpuRun>& merged) const {
        merged.clear();
        for (std::uint64_t k = 1; k <= std::min(kBeside, frame); ++k) {
            const Slot& s = slots_[(frame - k) % kKept];
            if (s.frame != frame - k) continue;
            if (s.pending != 0) { merged.clear(); return false; }
            merged.insert(merged.end(), s.runs.begin(), s.runs.end());
        }
        merge_runs(merged);
        return true;
    }
    mutable std::mutex mutex_;
    std::uint64_t newest_ = 0;
    std::array<Slot, kKept> slots_{};
};

}  // namespace jage::rhi
