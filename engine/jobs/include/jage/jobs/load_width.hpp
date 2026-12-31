#pragma once
// How many loaders work at once and how much is asked of the disk ahead of them, found while they load (manual 05, "Loading side by side").
// source: own, manual 05 "Loading side by side"
#include <cstdint>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::jobs {

// Goes up while more comes out and down while not less does; a step that did neither is taken back, and the next one goes the other way.
class Climb {
public:
    static constexpr double kStep = 1.5;
    Climb(double at, bool up) noexcept : at_(at), before_(at), up_(up) {}
    [[nodiscard]] double at() const noexcept { return at_; }
    void step(double least, double most) noexcept;
    [[nodiscard]] bool judge(double before, double after) noexcept;  // false: taken back

private:
    double at_, before_;
    bool up_;
};

// One thread at a time. While the loaders compute, the processor's threads decide; while they wait for the disk, what it gives does.
class LoadWidth {
public:
    struct Part { std::int64_t wall_ns = 0, cpu_ns = 0; std::uint64_t bytes = 0, files = 0; };  // bytes and files read from the disk
    explicit LoadWidth(std::uint32_t threads) noexcept : threads_(threads), lanes_(threads, false) {}
    void ended(const Part& part, std::int64_t now_ns) noexcept;
    void idled() noexcept { idle_ = true; }  // a loader found nothing to do: these parts say nothing
    [[nodiscard]] std::uint32_t threads() const noexcept { return threads_; }
    [[nodiscard]] std::uint32_t lanes() const noexcept;
    [[nodiscard]] std::uint64_t ahead_bytes() const noexcept;  // without a bound until something was read: the files' number holds then
    [[nodiscard]] std::uint64_t ahead_files() const noexcept;

private:
    void open(std::int64_t now_ns) noexcept;
    const std::uint32_t threads_;
    Climb lanes_, ahead_{0, true};
    Part sum_;
    std::uint64_t parts_ = 0, bytes_ = 0, files_ = 0;  // of these parts, and of all that were read
    std::int64_t since_ns_ = 0;
    double output_ = 0;       // before the last step, 0 where nothing is to be compared
    std::uint32_t rest_ = 0, missed_ = 0;  // windows until the next step, more of them with every step in a row that was taken back
    bool idle_ = false, stepped_ = false, ahead_turn_ = false;
};

}  // namespace jage::jobs

JAGE_FP_STRICT_END
