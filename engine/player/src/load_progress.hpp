#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "jage/platform/time.hpp"

// The loader's steps as the loading screen shows them (manual 26, "Loading screen"): the loader thread writes, the splash's thread reads.
namespace jage::player {

enum class LoadStep : std::uint8_t { Start, Files, Shaders, Code, Scenes, Warm, Done };

class LoadProgress {
public:
    // `made` counts the shader objects and pipelines of the process so far: rhi::compiled_objects.
    explicit LoadProgress(std::uint64_t (*made)() noexcept, std::int64_t (*clock)() noexcept = &platform::monotonic_ns) noexcept : count_(made), clock_(clock) {}
    // A built game's start hashes its files first; another start has no such step and its share of the bar goes to the others.
    void set_files(bool files) noexcept { files_.store(files, std::memory_order_relaxed); }
    // The shader objects and pipelines the last start of this game made in its two counted steps; 0: the engine's own count.
    void set_totals(std::uint64_t shaders, std::uint64_t warm) noexcept {
        if (shaders != 0) total_[0].store(shaders, std::memory_order_relaxed);
        if (warm != 0) total_[1].store(warm, std::memory_order_relaxed);
    }
    // A start nothing was recorded of and that has programs to make: each has its shader object, beside the engine's own.
    void expect(std::uint64_t programs) noexcept {
        std::uint64_t own = kEngineShaders;
        total_[0].compare_exchange_strong(own, own + programs, std::memory_order_relaxed);
    }
    // The steps before `step` are through. Step and count base are one word, so no reader pairs a new step with an old base.
    void begin(LoadStep step) noexcept {
        begun_ns_.store(clock_(), std::memory_order_relaxed);
        const std::uint64_t now = count_() & kBaseMask;
        const std::uint64_t was = state_.load(std::memory_order_relaxed);
        if (const int c = counted(static_cast<LoadStep>(was >> kStepShift)); c >= 0) made_[c].store(now - (was & kBaseMask), std::memory_order_relaxed);
        state_.store(static_cast<std::uint64_t>(step) << kStepShift | now, std::memory_order_release);  // a reader of the new step reads its begin
        reached_.fetch_or(1u << static_cast<unsigned>(step), std::memory_order_relaxed);
    }
    // The words of each step the load went through, in order and without counts: the log and the startup report carry them whether or not the screen draws them.
    [[nodiscard]] std::vector<std::string> reached_steps() const {
        std::vector<std::string> out;
        const std::uint32_t mask = reached_.load(std::memory_order_relaxed);
        for (unsigned i = 0; i < static_cast<unsigned>(LoadStep::Done); ++i)
            if ((mask & (1u << i)) != 0) out.emplace_back(words(static_cast<LoadStep>(i)));
        return out;
    }
    // Programs this start still has to make, of how many it asked for: the words name them and the shader step counts them. 0 of 0: it waits for none.
    void programs(std::uint64_t left, std::uint64_t asked) noexcept {
        programs_asked_.store(asked, std::memory_order_relaxed);
        programs_left_.store(left, std::memory_order_relaxed);
    }
    // The process a start waits for a debugger in, 0: it waits for none.
    void waits_for_debugger(std::uint32_t process) noexcept { debugger_.store(process, std::memory_order_relaxed); }
    [[nodiscard]] std::string debugger_words() const {
        const std::uint32_t process = debugger_.load(std::memory_order_relaxed);
        return process == 0 ? std::string() : "Waiting for a debugger: process " + std::to_string(process);
    }
    [[nodiscard]] LoadStep step() const noexcept { return static_cast<LoadStep>(state_.load(std::memory_order_relaxed) >> kStepShift); }
    // What a counted step made: 0 the renderer's start, 1 the warm-up.
    [[nodiscard]] std::uint64_t made(int counted_step) const noexcept { return made_[counted_step].load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t total(int counted_step) const noexcept { return total_[counted_step].load(std::memory_order_relaxed); }
    // The bar, 0 to 1: the steps through plus the counted share of the one at work.
    [[nodiscard]] double fraction() const noexcept {
        const std::uint64_t state = state_.load(std::memory_order_acquire);
        const LoadStep at = static_cast<LoadStep>(state >> kStepShift);
        if (at == LoadStep::Done) return 1.0;
        double all = 0, through = 0;
        for (int i = static_cast<int>(LoadStep::Files); i <= static_cast<int>(LoadStep::Warm); ++i) {
            const LoadStep s = static_cast<LoadStep>(i);
            const double w = s == LoadStep::Files && !files_.load(std::memory_order_relaxed) ? 0.0 : kWeight[i];
            all += w;
            if (i < static_cast<int>(at)) through += w;
            else if (s == at) through += w * part(s, state);
        }
        return all > 0 ? through / all : 0.0;
    }
    // The step at work in words, with the programs a start waits for; empty when the load is through and waits for none.
    [[nodiscard]] std::string status() const {
        const LoadStep at = step();
        const std::uint64_t left = programs_left_.load(std::memory_order_relaxed);
        if (left == 0) return at == LoadStep::Done ? std::string() : std::string(words(at));
        return std::string(words(at == LoadStep::Done ? LoadStep::Warm : at)) + ", " + std::to_string(left) + (at == LoadStep::Shaders ? " left" : " shaders left");
    }

private:
    [[nodiscard]] static constexpr const char* words(LoadStep s) noexcept {
        switch (s) {
            case LoadStep::Start: return "Starting";
            case LoadStep::Files: return "Verifying files";
            case LoadStep::Shaders: return "Preparing shaders";
            case LoadStep::Code: return "Loading game";
            case LoadStep::Scenes: return "Loading scenes";
            case LoadStep::Warm: return "Preparing the first frame";
            case LoadStep::Done: break;
        }
        return "";
    }
    // the engine's own counts for a start nothing was recorded of: the test game's on Metal, measured
    static constexpr std::uint64_t kEngineShaders = 135, kEngineWarm = 26;
    static constexpr double kWeight[] = {0.0, 0.10, 0.45, 0.15, 0.15, 0.15};
    [[nodiscard]] static constexpr int counted(LoadStep s) noexcept { return s == LoadStep::Shaders ? 0 : s == LoadStep::Warm ? 1 : -1; }
    static constexpr int kStepShift = 56;
    static constexpr std::uint64_t kBaseMask = (std::uint64_t{1} << kStepShift) - 1;
    [[nodiscard]] std::uint64_t ready(std::uint64_t state) const noexcept { return (count_() & kBaseMask) - (state & kBaseMask); }
    // a count that passes its total stays just under the step's end
    [[nodiscard]] double part(LoadStep s, std::uint64_t state) const noexcept {
        const int c = counted(s);
        if (c < 0) {  // nothing to count: the bar goes on with the time, half of the step in two seconds and never to its end
            const double t = static_cast<double>(std::max<std::int64_t>(clock_() - begun_ns_.load(std::memory_order_relaxed), 0)) / 1e9;
            return t / (t + 2.0);
        }
        const std::uint64_t asked = s == LoadStep::Shaders ? programs_asked_.load(std::memory_order_relaxed) : 0;
        const std::uint64_t n = ready(state) + asked - std::min(asked, programs_left_.load(std::memory_order_relaxed));
        return static_cast<double>(n) / static_cast<double>(std::max(total(c) + asked, n + 1));
    }
    std::uint64_t (*count_)() noexcept;
    std::int64_t (*clock_)() noexcept;
    std::atomic<std::int64_t> begun_ns_{0};  // when the step at work began
    std::atomic<std::uint64_t> state_{0};  // the step in the top byte, the count at its begin below
    std::atomic<bool> files_{false};
    std::atomic<std::uint32_t> reached_{1u};  // a bit per step begun; Start is the state before any begin
    std::atomic<std::uint64_t> made_[2] = {0, 0};
    std::atomic<std::uint64_t> total_[2] = {kEngineShaders, kEngineWarm};
    std::atomic<std::uint64_t> programs_left_{0}, programs_asked_{0};
    std::atomic<std::uint32_t> debugger_{0};
};

}  // namespace jage::player
