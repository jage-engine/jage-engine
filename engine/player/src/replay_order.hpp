#pragma once
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jage/renderer/quality.hpp"
#include "jage/rhi/rhi.hpp"
#include "replay_lanes.hpp"

namespace jage::player::detail {

// A quality tier the list beside play is made for, with the rays it draws; no name: none.
struct ReplayTier {
    std::string name;
    renderer::ReplaySettings rays;
    [[nodiscard]] bool operator==(const ReplayTier& o) const noexcept { return name == o.name && rays.reflections == o.rays.reflections && rays.transparent == o.rays.transparent; }
};

// The tier whose pipelines the list beside play makes next: the one that runs or is asked for, then the one a check may lower it to (manual 26, "Prewarm").
class ReplayOrder {
public:
    void begin();
    void end();
    // The frame's thread, every frame.
    void want(const ReplayTier& runs, const ReplayTier& below);
    // The list's thread, as all below: none once every wanted tier is made.
    [[nodiscard]] std::optional<ReplayTier> next() const;
    [[nodiscard]] bool turned(const ReplayTier& tier) const;  // another one comes first by now, or none does
    void done(const ReplayTier& tier);
    [[nodiscard]] bool rest();  // until a tier is wanted that is not made; false: the run ends

private:
    [[nodiscard]] const ReplayTier* first() const;  // under the mutex

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    ReplayTier runs_, below_;
    std::vector<ReplayTier> done_;
    bool ended_ = false;
};

// The pipelines of `left` that `tier` draws and the device takes.
[[nodiscard]] std::vector<std::uint8_t> pipelines_of_tier(const rhi::Device& device, const ReplayTier& tier, std::span<const std::uint8_t> left);
// Makes those on `lanes` and takes them out of `left`. `step` stands before each one, false ends the run. False: it ended or the order turned, and the ones it did not come to stay in `left`.
[[nodiscard]] bool replay_tier(rhi::Device& device, const ReplayOrder& order, const ReplayTier& tier, ReplayLanes& lanes, const std::function<bool()>& step, std::vector<std::uint8_t>& left, std::size_t& made);

}  // namespace jage::player::detail
