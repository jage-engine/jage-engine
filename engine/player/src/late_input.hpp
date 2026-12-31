#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "jage/player/player.hpp"

namespace jage::player::detail {

inline bool live_input(const Options& o) noexcept {
    return o.window && !o.server && !o.headless && !o.max_speed && !o.cap_over_vsync && !o.shader_census &&
           !o.hardware_test && !o.recapture_mode && o.fixed_hz == 0 && o.input.empty() && o.ar_replay.empty();
}

struct InputPlan {
    std::int64_t input_ns = 0, target_ns = 0, forecast_ns = 0, wait_ns = 0;
};

class InputPacer {
public:
    void configure(std::int64_t period) noexcept {
        if (period == period_) return;
        *this = {};
        period_ = period;
    }

    void main_work(const InputPlan& last, std::int64_t busy) noexcept {
        if (last.target_ns > 0 && busy + card_ > last.target_ns - last.input_ns) miss();
    }

    void work(std::int64_t cpu, std::int64_t gpu, std::int64_t submitted, std::int64_t target) noexcept {
        if (period_ <= 0) return;
        if (target > 0 && submitted + std::max(gpu, card_) > target) miss();
        if (cpu <= 0 || gpu <= 0) {
            if (++missing_ >= 3) { samples_ = 0; previous_ = 0; }
            return;
        }
        missing_ = 0;
        cpu_[cursor_] = cpu;
        gpu_[cursor_] = gpu;
        cursor_ = (cursor_ + 1) % cpu_.size();
        samples_ = std::min(samples_ + 1, cpu_.size());
        // Nearest-rank p95 of sixteen values is the largest. Card readings trail submissions.
        card_ = *std::max_element(gpu_.begin(), gpu_.end());
    }

    void displayed(std::uint64_t id, std::int64_t at) noexcept {
        if (period_ <= 0 || id <= last_id_ || at <= shown_) return;
        if (shown_ > 0) {
            const auto frames = id - last_id_;
            const auto gap = at - shown_;
            if (frames > 4 || std::abs(gap - static_cast<std::int64_t>(frames) * period_) > period_ / 32) {
                miss();
            } else {
                if (stable_ < 8) ++stable_;
                if (stable_ >= 8) reserve_ = std::max<std::int64_t>(0, reserve_ - kMargin);
            }
        }
        last_id_ = id;
        shown_ = at;
    }

    InputPlan plan(std::int64_t now, bool enabled) noexcept {
        InputPlan out{now};
        if (samples_ != cpu_.size()) return out;
        out.forecast_ns = *std::max_element(cpu_.begin(), cpu_.end()) + card_;
        if (!enabled || stable_ < 8 || now < shown_ || now - shown_ > 3 * period_ || out.forecast_ns + kMargin + reserve_ >= period_) {
            previous_ = 0;
            return out;
        }
        // Keep one input per tick even when the next simulation overlaps this frame's submit.
        auto due = now + period_ - (now - shown_) % period_;
        if (previous_ > 0) {
            if (now >= previous_ + period_) { miss(); return out; }
            if (due < previous_ + period_ / 2) due += period_;
        }
        const auto spare = due - now - out.forecast_ns - kMargin - reserve_;
        if (spare <= 0 || spare > period_) { previous_ = 0; return out; }
        previous_ = out.target_ns = due;
        out.wait_ns = spare;
        return out;
    }

    template<class Clock, class Sleep>
    InputPlan read(Clock clock, Sleep sleep, bool enabled) {
        auto out = plan(clock(), enabled);
        if (out.wait_ns > 0) {
            sleep(out.wait_ns);
            const auto woke = clock();
            out.wait_ns = woke - out.input_ns;
            out.input_ns = woke;
            if (woke + out.forecast_ns > out.target_ns) miss();
        }
        return out;
    }

private:
    void miss() noexcept { stable_ = 0; previous_ = 0; reserve_ = period_; }

    static constexpr std::int64_t kMargin = 1'000'000;
    std::array<std::int64_t, 16> cpu_{}, gpu_{};
    std::size_t cursor_ = 0, samples_ = 0;
    int stable_ = 0, missing_ = 0;
    std::uint64_t last_id_ = 0;
    std::int64_t period_ = 0, previous_ = 0, shown_ = 0, reserve_ = 0, card_ = 0;
};

// The render thread publishes work at submit. The display can answer after both frame threads have moved on.
struct InputFrame {
    std::uint64_t id = 0;
    InputPlan plan;
    std::int64_t refresh_ns = 0, stalls_ns = 0, cpu_ns = 0, gpu_ns = 0;
    std::atomic<std::int64_t> submitted{0}, shown{0};

    void submit(std::int64_t now, std::int64_t gpu) noexcept {
        cpu_ns = std::max<std::int64_t>(1, now - plan.input_ns - stalls_ns);
        gpu_ns = gpu;
        submitted.store(now, std::memory_order_release);
    }
};

using InputPicture = std::shared_ptr<InputFrame>;

class InputHistory {
public:
    void clear() noexcept {
        pacer.configure(0);
        frames_ = {};
        period_ = 0;
        count_ = work_id_ = 0;
    }

    InputPicture begin(std::int64_t refresh, int vsync, std::uint64_t lag) {
        const auto period = refresh * vsync;
        if (period != period_) {
            clear();
            period_ = period;
            pacer.configure(period);
        }
        // Old card results still in flight at a scene or size change do not seed the new history.
        for (std::size_t i = 0; i < frames_.size(); ++i) {
            const auto& picture = frames_[(count_ + i) % frames_.size()];
            if (!picture) continue;
            const auto submitted = picture->submitted.load(std::memory_order_acquire);
            if (submitted && picture->id > work_id_) {
                work_id_ = picture->id;
                if (work_id_ > lag) pacer.work(picture->cpu_ns, picture->gpu_ns, submitted - picture->stalls_ns, picture->plan.target_ns);
            }
            const auto shown = picture->shown.load(std::memory_order_relaxed);
            if (shown >= submitted && submitted) pacer.displayed(picture->id, shown);
        }
        auto& current = frames_[count_ % frames_.size()];
        if (current && current.use_count() == 1) {
            current->plan = {};
            current->stalls_ns = 0;
            current->submitted.store(0, std::memory_order_relaxed);
            current->shown.store(0, std::memory_order_relaxed);
        } else current = std::make_shared<InputFrame>();
        current->id = ++count_;
        current->refresh_ns = refresh;
        return current;
    }

    InputPacer pacer;
private:
    std::array<InputPicture, 8> frames_{};
    std::int64_t period_ = 0;
    std::uint64_t count_ = 0, work_id_ = 0;
};

struct PresentRow {
    std::int64_t input_ns, present_ns;
    InputPicture picture;
};

inline std::string present_times_csv(const std::vector<PresentRow>& rows) {
    std::string csv = "input_ns,present_ns,wait_ns,forecast_ns,display_ns,cpu_ns,gpu_ns,refresh_ns\n";
    for (const auto& [input, present, picture] : rows) {
        csv += std::to_string(input) + "," + std::to_string(present);
        if (!picture) { csv += ",0,0,0,0,0,0\n"; continue; }
        const auto shown = picture->shown.load(std::memory_order_relaxed);
        csv += "," + std::to_string(picture->plan.wait_ns) + "," + std::to_string(picture->plan.forecast_ns) +
               "," + std::to_string(shown >= input ? shown : 0) + "," + std::to_string(picture->cpu_ns) +
               "," + std::to_string(picture->gpu_ns) + "," + std::to_string(picture->refresh_ns) + "\n";
    }
    return csv;
}

}  // namespace jage::player::detail
