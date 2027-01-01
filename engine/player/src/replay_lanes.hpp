#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>

#include "jage/platform/application.hpp"

namespace jage::player::detail {

// What the machine says while the list beside play is made.
struct ReplayLook {
    platform::SystemCpuTimes cpu;
    std::optional<std::uint64_t> free_bytes;  // none: the system does not say
    std::int64_t now_ns = 0;
    [[nodiscard]] static ReplayLook of_the_machine() noexcept;
};

// How many pipelines of the list are made side by side: so many that one core stays idle, while more memory stays free than went (manual 26, "Prewarm").
class ReplayWidth {
public:
    ReplayWidth(std::uint32_t most, const ReplayLook& start) noexcept : most_(most > 1 ? most : 1), start_bytes_(start.free_bytes), last_(start) {}
    // `worked_ns`: what all lanes together were at work since the start.
    void look(const ReplayLook& now, std::int64_t worked_ns) noexcept;
    [[nodiscard]] std::uint32_t lanes() const noexcept { return lanes_; }

private:
    static constexpr std::int64_t kBetweenNs = 250'000'000;  // systems count their cores' time in steps of 10 ms and more
    const std::uint32_t most_;
    const std::optional<std::uint64_t> start_bytes_;
    ReplayLook last_;
    std::int64_t last_worked_ns_ = 0;
    std::uint32_t lanes_ = 1;
};

// Makes pieces side by side: the calling thread and threads of low priority beside it, as many as a ReplayWidth allows while they work.
class ReplayLanes {
public:
    using Look = std::function<ReplayLook()>;
    explicit ReplayLanes(std::uint32_t most, Look look = &ReplayLook::of_the_machine) : look_(std::move(look)), width_(most, look_()) {}
    // body(i) for every i below `count`. `step` stands before each on its lane's thread; one false ends the run once the pieces at work are through, and run() answers false.
    [[nodiscard]] bool run(std::size_t count, const std::function<void(std::size_t)>& body, const std::function<bool()>& step);
    [[nodiscard]] std::uint32_t most_at_once() const noexcept { return seen_; }  // in every run so far

private:
    struct Run;
    const Look look_;
    ReplayWidth width_;
    std::int64_t worked_ns_ = 0;
    std::uint32_t seen_ = 0;
};

}  // namespace jage::player::detail
