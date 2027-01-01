// source: own, manual 26 "Prewarm"
#include "replay_order.hpp"

#include <algorithm>
#include <atomic>

namespace jage::player::detail {

void ReplayOrder::begin() {
    const std::lock_guard lock(mutex_);
    runs_ = below_ = {};
    done_.clear();
    ended_ = false;
}

void ReplayOrder::end() {
    {
        const std::lock_guard lock(mutex_);
        ended_ = true;
    }
    changed_.notify_all();
}

void ReplayOrder::want(const ReplayTier& runs, const ReplayTier& below) {
    {
        const std::lock_guard lock(mutex_);
        if (runs == runs_ && below == below_) return;
        runs_ = runs;
        below_ = below;
    }
    changed_.notify_all();
}

const ReplayTier* ReplayOrder::first() const {
    for (const ReplayTier* tier : {&runs_, &below_})
        if (!tier->name.empty() && std::ranges::find(done_, *tier) == done_.end()) return tier;
    return nullptr;
}

std::optional<ReplayTier> ReplayOrder::next() const {
    const std::lock_guard lock(mutex_);
    const ReplayTier* tier = first();
    return tier != nullptr ? std::optional(*tier) : std::nullopt;
}

bool ReplayOrder::turned(const ReplayTier& tier) const {
    const std::lock_guard lock(mutex_);
    const ReplayTier* now = first();
    return now == nullptr || !(*now == tier);
}

void ReplayOrder::done(const ReplayTier& tier) {
    const std::lock_guard lock(mutex_);
    done_.push_back(tier);
}

bool ReplayOrder::rest() {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return ended_ || first() != nullptr; });
    return !ended_;
}

std::vector<std::uint8_t> pipelines_of_tier(const rhi::Device& device, const ReplayTier& tier, std::span<const std::uint8_t> left) {
    return rhi::supported_pipeline_list(tier.rays.pipelines(rhi::pipeline_list_of_tier(left, tier.name)), device.capabilities());
}

bool replay_tier(rhi::Device& device, const ReplayOrder& order, const ReplayTier& tier, const std::function<bool()>& step, std::vector<std::uint8_t>& left, std::size_t& made) {
    const std::vector<std::uint8_t> list = tier.rays.pipelines(rhi::pipeline_list_of_tier(left, tier.name));
    std::vector<std::uint8_t> came_to;
    std::atomic<bool> stop{false};
    const rhi::ParallelFor one_by_one = [&](std::size_t count, const std::function<void(std::size_t)>& body) {
        for (std::size_t i = 0; i < count; ++i) {
            if (!step() || order.turned(tier)) { stop.store(true); return; }
            body(i);
        }
    };
    made += rhi::replay_pipelines(device, list, &stop, one_by_one, rhi::ReplayPart::Pipelines, &came_to);
    left = rhi::subtract_pipeline_lists(left, stop.load() ? came_to : list);
    return !stop.load();
}

}  // namespace jage::player::detail
