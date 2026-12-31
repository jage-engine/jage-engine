#pragma once
#include <cstdint>
#include <span>
#include <vector>

#include "jage/renderer/renderer.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/residency.hpp"

namespace jage::player {

// Tells the renderer which parts of a streamed world came in and which are on their way, for the captures of its reflection probes
// (manual 15, "A capture and its surroundings"). The player and the editor's Scene view run the same one. Frame thread.
class StreamArrivals {
public:
    void start(const streaming::WorldIndex& index);
    void switched(std::uint32_t unit, bool drawn);  // ChunkAssets::sources_drawn
    // After the residency's commit and before the frame extracts. `terrain`: the world draws one; `building`: the units whose tiles it makes.
    void frame(renderer::Renderer& renderer, const streaming::Residency& residency, bool terrain, std::span<const std::uint32_t> building);

private:
    [[nodiscard]] renderer::local_shadows::Box box(std::uint32_t unit) const;
    [[nodiscard]] renderer::local_shadows::Box ground(std::uint32_t unit) const;  // its grid cell, at any height
    const streaming::WorldIndex* index_ = nullptr;
    std::vector<std::uint8_t> drawn_;  // per unit: its rows draw
    std::vector<renderer::local_shadows::Box> entered_;
    bool told_ = false;                // the renderer holds parts on their way
};

}  // namespace jage::player
