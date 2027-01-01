#pragma once
// --frame-summary (manual 26, "Frame summary"): the run's frame times and steps in a bounded ring and their statistics at exit.
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"

namespace jage::player::detail {

constexpr std::size_t kFrameSummaryCapacity = 36000;  // the last ten minutes at 60 Hz
constexpr std::size_t kFrameSummaryWarmup = 60;       // the first frames of a run are left out
constexpr std::size_t kWorstFrames = 10;

// Keep only the indices while profiling. A render job can still add time to a previous frame.
struct SlowFrames {
    struct Frame {
        std::uint64_t number, first, end;
        std::int64_t ns;
        std::int64_t cpu_ns = 0;
    };
    std::array<Frame, kWorstFrames> frames{};
    std::size_t count = 0;

    void add(Frame frame, std::int64_t Frame::*metric = &Frame::ns) noexcept {
        if (frame.first >= frame.end) return;
        std::size_t i = count;
        while (i > 0 && frames[i - 1].*metric < frame.*metric) {
            if (i < frames.size()) frames[i] = frames[i - 1];
            --i;
        }
        if (i < frames.size()) {
            frames[i] = frame;
            if (count < frames.size()) ++count;
        }
    }
};

// The last `capacity` frame times with each frame's steps, number, step reached and whether the app was inactive (no statistic takes those);
// the storage is taken once, so a frame's add allocates nothing. Frame 0 counts the ring's own adds from 1.
class FrameTimeRing {
public:
    explicit FrameTimeRing(std::size_t capacity = kFrameSummaryCapacity)
        : ns_(capacity > 0 ? capacity : 1, 0), steps_(ns_.size(), 0), frame_(ns_.size(), 0), at_step_(ns_.size(), 0), inactive_(ns_.size(), 0) {}
    void add(std::int64_t ns, std::uint32_t steps = 1, std::uint64_t at_step = 0, std::uint64_t frame = 0, bool inactive = false) noexcept {
        const auto at = static_cast<std::size_t>(total_ % ns_.size());
        ns_[at] = ns;
        steps_[at] = steps;
        frame_[at] = frame != 0 ? frame : total_ + 1;
        at_step_[at] = at_step;
        inactive_[at] = inactive ? 1 : 0;
        ++total_;
    }
    [[nodiscard]] std::uint64_t total() const noexcept { return total_; }
    [[nodiscard]] std::size_t held() const noexcept { return total_ < ns_.size() ? static_cast<std::size_t>(total_) : ns_.size(); }
    // the held times, oldest first
    [[nodiscard]] std::vector<std::int64_t> in_order() const;
    [[nodiscard]] std::vector<std::uint32_t> steps_in_order() const;
    [[nodiscard]] std::vector<std::uint64_t> frames_in_order() const;
    [[nodiscard]] std::vector<std::uint64_t> at_steps_in_order() const;
    [[nodiscard]] std::vector<std::uint8_t> inactive_in_order() const;

private:
    template <typename T> [[nodiscard]] std::vector<T> ordered(const std::vector<T>& v) const;
    std::vector<std::int64_t> ns_;
    std::vector<std::uint32_t> steps_;
    std::vector<std::uint64_t> frame_, at_step_;
    std::vector<std::uint8_t> inactive_;
    std::uint64_t total_ = 0;
};

struct FrameStats {
    std::uint64_t total = 0;    // frames the run timed
    std::uint64_t counted = 0;  // frames the numbers are of
    std::uint64_t warmup = 0;   // warm-up frames left out; 0 when the run had no more than the warm-up
    bool all = false;           // the run had no more frames than the warm-up: every frame counts
    double mean_ms = 0, median_ms = 0, p95_ms = 0, largest_ms = 0;
    std::uint64_t largest_frame = 0, largest_step = 0;  // the largest counted frame's number and the simulation step it ran at
    struct Worst { double ms = 0; std::uint64_t frame = 0, step = 0; };
    std::vector<Worst> worst;  // the longest counted frames, longest first (the earlier of equal ones first), kWorstFrames at most
    std::uint64_t over_16_7 = 0, over_33_3 = 0;  // frames longer than 16.7 ms and 33.3 ms
    std::uint64_t steps[4] = {};                 // counted frames that ran 0, 1, 2 and 3 or more simulation steps
    std::uint64_t inactive = 0, inactive_stretches = 0, inactive_first = 0;  // frames after the warm-up the app was not active in, their runs, the first one's number
    [[nodiscard]] bool all_inactive() const noexcept { return counted == 0 && inactive > 0; }
};

// Median of an even count: the mean of the two middle times; p95: the nearest rank, the ceil(0.95 n)-th shortest.
[[nodiscard]] FrameStats frame_stats(const FrameTimeRing& ring, std::size_t warmup = kFrameSummaryWarmup);
// The two lines the player prints: the frame times with the drawable (width 0: none), then the steps per frame.
[[nodiscard]] std::string frame_summary_line(const FrameStats& s, std::uint32_t width, std::uint32_t height, float scale);
[[nodiscard]] core::json::Value frame_summary_json(const FrameStats& s, std::uint32_t width, std::uint32_t height, float scale);

// The weather renderer's sky-view tables over the whole run (manual 38, "The table's cadence"); sky false: no line.
struct SkyTableSummary {
    bool sky = false;
    std::uint32_t built = 0, waited = 0, late = 0, late_frames = 0, yields = 0, shown_again = 0;
    double worst_wait_ms = 0;
};
// What the lines after the steps line say: the pipelines made after the first shown frame, the display's period (0: unknown), the sky tables.
struct SummaryMore {
    std::uint64_t pipelines = 0;   // pipelines the device made after the first shown frame (rhi::compile_stats)
    std::int64_t pipeline_ns = 0;  // their creation time, summed over threads
    std::int64_t period_ns = 0;    // the display's period while it paced the frames, 0 when it did not say
    std::uint64_t kept_ahead = 0;  // pipelines the replay made that no create took, at the end (rhi::Device::kept_ahead)
    SkyTableSummary sky;
};
constexpr std::size_t kPerSecondFrames = 60, kPerSecondEntries = 180;
// The late frames (over 1.25 display periods, over 20 ms without a period) and the worst frame of every 60 counted frames, the last 180.
struct SecondStats { std::uint32_t late = 0; double worst_ms = 0; };
[[nodiscard]] std::vector<SecondStats> per_second(const FrameTimeRing& ring, std::int64_t period_ns, std::size_t warmup = kFrameSummaryWarmup);
// The lines after the steps line, each after a newline: "pipelines made after the first frame: ...", "pipelines kept ahead at the end: N",
// "per second (late/worst ms): ..." and with a sky "sky tables: ...".
[[nodiscard]] std::string frame_summary_more(const FrameTimeRing& ring, const SummaryMore& m, std::size_t warmup = kFrameSummaryWarmup);
void frame_summary_more_json(core::json::Value& summary, const FrameTimeRing& ring, const SummaryMore& m, std::size_t warmup = kFrameSummaryWarmup);

// The client clocks of the run's networked worlds (manual 27, "Frame summary of a client"): one sample a client each counted frame.
struct ClientClockSample {
    bool synchronised = false, locked = false;
    std::uint64_t step_pairs = 0, unlocked_frames = 0, placements = 0, skipped_ticks = 0;
    std::uint32_t input_groups = 0;
    double margin_ticks = 0, lead_ticks = 0, command_slack = 0;
};
class ClientClockSummary {
public:
    // `client` tells the clients apart; a client's first kFrameSummaryWarmup synchronised frames are its warm-up
    void add(const void* client, std::string_view name, const ClientClockSample& s);
    [[nodiscard]] std::string lines() const;  // a line a client, each after a newline; empty without clients
    void json(core::json::Value& summary) const;  // "clients": an object a client

private:
    struct Entry {
        const void* client = nullptr;
        std::string name;
        ClientClockSample base, last;
        std::uint64_t synced = 0, counted = 0, unlocked = 0;
        std::uint64_t first_lock = 0, first_command = 0, unlocked_after_lock = 0;  // synchronised frames from 1, 0 for none
        double least_margin = 1;
    };
    std::vector<Entry> entries_;
};

// A graph slot can serve a different camera by the time its timestamps arrive.
class TimedPasses {
public:
    template<class Frame, class Write>
    void collect(const Frame& data, std::uint32_t flight, std::uint64_t index, std::string prefix, Write write) {
        slots_.resize(flight ? flight : 1u);
        Slot& slot = slots_[data.frame % slots_.size()];
        if (slot.frame == data.timed_frame && data.timed_frame < data.frame)
            for (const auto& p : data.timed) write(slot.index, slot.prefix + p.name, p.gpu_ns, p.beside_ns);
        slot.frame = data.frame;
        slot.index = index;
        slot.prefix = std::move(prefix);
    }
private:
    struct Slot { std::uint64_t frame = ~std::uint64_t{0}, index = 0; std::string prefix; };
    std::vector<Slot> slots_;
};

// --pass-times - (manual 26, "Pass times"): the frame's GPU time, each timed pass's and the frame's CPU side over the frames after the warm-up.
class PassTimeSummary {
public:
    struct Cpu { std::int64_t frame_ns = 0, drawable_ns = 0, gate_ns = 0; std::uint64_t draws = 0, triangles = 0; std::uint32_t shadow_atlas = 0; };
    // the render thread: one frame's timed passes, then end_gpu_frame with the time its recording took
    void add_pass(std::string_view name, std::uint64_t gpu_ns, std::uint64_t beside_ns = 0);  // rendergraph::PassStats
    void add_frame_gpu(std::uint64_t frame, std::uint64_t gpu_ns);  // index when drawn, excluding inactive samples at the caller
    void end_gpu_frame(std::int64_t render_ns, bool inactive = false);  // an inactive frame's passes are left out
    // the frame thread: one presented frame
    void add_cpu_frame(const Cpu& c, bool inactive = false);
    // The lines printed at exit, each ending in a newline; empty when no frame was timed.
    [[nodiscard]] std::string lines() const;

private:
    struct Gpu {
        std::uint64_t frames = 0;
        struct Pass { std::uint64_t ns = 0, beside_ns = 0; };
        std::map<std::string, Pass, std::less<>> passes;
        std::int64_t render_ns = 0;
        std::uint64_t frame_ns = 0, timed = 0;  // the frame timer's spans and the frames that had one
    };
    struct Side {
        std::uint64_t frames = 0;
        Cpu sum;
    };
    Gpu gpu_all_, gpu_after_, gpu_frame_;
    Side cpu_all_, cpu_after_;
    std::uint64_t gpu_frames_ = 0, cpu_frames_ = 0, inactive_ = 0;
};

}  // namespace jage::player::detail
