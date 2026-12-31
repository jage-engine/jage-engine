#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "jage/renderer/renderer.hpp"

namespace jage::editor {

// A renderer's part as an edit measures it: matrix and bounds relative to the render origin, and its entity (0: none).
struct PlacedInstance {
    const float *world, *bounds_min, *bounds_max;
    std::uint64_t entity;
};

// The last frame's store, or the same renderers where the document places them while the game's systems move the picture.
class PlacedInstances {
public:
    PlacedInstances(const renderer::Renderer& renderer, const std::vector<renderer::MeasuredInstance>* edited) : renderer_(&renderer), edited_(edited) {}
    [[nodiscard]] std::size_t size() const { return edited_ != nullptr ? edited_->size() : renderer_->instances().size(); }
    [[nodiscard]] PlacedInstance operator[](std::size_t i) const {
        if (edited_ != nullptr) { const renderer::MeasuredInstance& m = (*edited_)[i]; return {m.world, m.bounds_min, m.bounds_max, m.entity}; }
        const renderer::GpuInstance& g = renderer_->instances()[i];
        return {g.world, g.bounds_min, g.bounds_max, renderer_->store_entity(static_cast<std::uint32_t>(i))};
    }
private:
    const renderer::Renderer* renderer_;
    const std::vector<renderer::MeasuredInstance>* edited_;
};

}  // namespace jage::editor
