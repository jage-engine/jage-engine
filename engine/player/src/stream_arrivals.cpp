#include "jage/player/stream_arrivals.hpp"

#include <limits>
#include <utility>

namespace jage::player {

namespace {
constexpr float kFar = std::numeric_limits<float>::max();
}  // namespace

void StreamArrivals::start(const streaming::WorldIndex& index) {
    index_ = &index;
    drawn_.assign(index.unit_count(), 0);
    entered_.clear();
}

renderer::local_shadows::Box StreamArrivals::box(std::uint32_t unit) const {
    const streaming::ChunkRecord& r = index_->record(index_->unit_chunk(unit));
    return {{r.min[0], r.min[1], r.min[2]}, {r.max[0], r.max[1], r.max[2]}};
}

renderer::local_shadows::Box StreamArrivals::ground(std::uint32_t unit) const {
    const streaming::ChunkRecord& r = index_->record(index_->unit_chunk(unit));
    const streaming::GridLookup& g = index_->grid();
    const float x = static_cast<float>(g.origin_x + r.x * g.cell), z = static_cast<float>(g.origin_z + r.z * g.cell), side = static_cast<float>(g.cell);
    return {{x, -kFar, z}, {x + side, kFar, z + side}};
}

void StreamArrivals::switched(std::uint32_t unit, bool drawn) {
    if (unit >= drawn_.size() || (drawn_[unit] != 0) == drawn) return;
    drawn_[unit] = drawn ? 1 : 0;
    if (drawn) entered_.push_back(box(unit));
}

void StreamArrivals::frame(renderer::Renderer& renderer, const streaming::Residency& residency, bool terrain, std::span<const std::uint32_t> building) {
    if (index_ == nullptr) return;
    std::vector<renderer::local_shadows::Box> coming, grounds;
    if (renderer.wants_scene_arrivals()) {
        // the distant picture and the terrain's tiles lie all around: one part without an end stands for them
        if (!building.empty() || residency.pending_proxies() != 0) coming.push_back({{-kFar, -kFar, -kFar}, {kFar, kFar, kFar}});
        else if (std::uint32_t left = residency.pending_activations(); left != 0)
            for (std::uint32_t u = 0; u < drawn_.size() && left != 0; ++u) if (residency.requested(u)) { coming.push_back(box(u)); --left; }
        // the ground by itself, for the renders a script asks for: the tiles in the making and those still being read
        const auto add = [&](std::uint32_t u) {
            const std::uint32_t chunk = streaming::ground_chunk(u, index_->chunk_count());
            if (u < drawn_.size() && chunk != streaming::kNoChunk && index_->record(chunk).x != streaming::kGraphCoordinate) grounds.push_back(ground(u));
        };
        if (terrain) {
            for (const std::uint32_t u : building) add(u);
            if (std::uint32_t left = residency.pending_loads(); left != 0)
                for (std::uint32_t u = 0; u < drawn_.size() && left != 0; ++u) if (residency.state(u) == streaming::ChunkState::Loading) { add(u); --left; }
        }
    }
    const bool any = !coming.empty() || !grounds.empty();
    if (!entered_.empty() || any || told_) renderer.set_scene_arrivals(entered_, std::move(coming), std::move(grounds));
    told_ = any;
    entered_.clear();
}

}  // namespace jage::player
