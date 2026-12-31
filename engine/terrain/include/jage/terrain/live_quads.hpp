#pragma once
#include <memory>

#include "jage/terrain/live_stroke.hpp"

// A paint or hole stroke of many dabs held in memory (manual 42, "Strokes of many dabs"): LiveStroke's twin over the world's quads.
namespace jage::terrain {

class LiveQuads {
public:
    LiveQuads(std::string_view world_directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, std::shared_ptr<const platform::ResolvedRoot> root);
    ~LiveQuads();
    LiveQuads(const LiveQuads&) = delete;
    LiveQuads& operator=(const LiveQuads&) = delete;

    // One dab of Brush::Paint or Brush::Hole; false changes nothing. The first dab fixes which of the two the stroke is.
    [[nodiscard]] bool add(const Stroke& dab, std::string& error);
    void reset() noexcept;                        // back to the files; the quads that changed are dirty
    [[nodiscard]] GlobalRect take_dirty() noexcept;  // global quads changed since the last call
    [[nodiscard]] const GlobalRect& touched() const noexcept;
    // A global quad as it stands: its world layer, or kCutQuad where a hole cuts it; reads its tile on first use.
    [[nodiscard]] bool quad(std::uint32_t x, std::uint32_t z, std::uint8_t& out, std::string& error);
    // The layer painted on a quad, also under a hole.
    [[nodiscard]] bool blend(std::uint32_t x, std::uint32_t z, std::uint16_t& out, std::string& error);  // terrain.blend's word
    [[nodiscard]] bool layer(std::uint32_t x, std::uint32_t z, std::uint8_t& out, std::string& error);
    [[nodiscard]] bool finish(StrokeEdit& out, std::string& error);

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::terrain
