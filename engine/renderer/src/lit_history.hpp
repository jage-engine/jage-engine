// source: own, manual 15 "Traced reflections"
#pragma once
#include <map>
#include <span>
#include <string>

#include "screen_passes.hpp"

namespace jage::renderer {

// The view a pass over the screen works in, relative to the render origin.
struct ScreenView {
    Mat4 camera, raster, view_projection;  // the camera's rigid placement, its jittered projection, their product
    schema::Vec3 origin{};
    float near_plane = 0.1f, far_plane = 1000, exposure = 1;
    float anchor[3] = {0, 0, 0};           // from the render origin to the scene clipmap's anchor
    std::uint32_t width = 0, height = 0, divider = 1, blue_noise = 0;
    bool orthographic = false, temporal = true;
};

// The last frame's opaque colour with its fog taken out, for every camera whose passes ask for it (manual 15, "Traced reflections").
class LitHistory {
public:
    explicit LitHistory(rhi::Device& device) : device_(device) {}
    ~LitHistory();
    LitHistory(const LitHistory&) = delete;
    LitHistory& operator=(const LitHistory&) = delete;
    [[nodiscard]] bool ready();        // the kernels are built; until then no camera has a history
    void begin_frame(bool wanted);     // once a frame; frees what no camera asked for in a while, everything when not wanted
    void cut() noexcept;
    void clear();
    // the camera's history at this size; null where the device refuses the textures. A reference frame changes nothing of it.
    [[nodiscard]] LitCamera* open(const ExtractedCamera& camera, std::uint64_t world, std::uint32_t width, std::uint32_t height, std::uint32_t divider, bool cut, bool reference);
    [[nodiscard]] ScreenFrameBlock block(const LitCamera& camera, const ScreenView& view, const DepthPyramidLayout& pyramid) const;
    // the frame's opaque colour becomes the history the next frame reads; `fog` holds what its fog is made of
    void capture(rendergraph::Graph& graph, LitCamera& camera, const ScreenView& view, rendergraph::BufferId constants, rhi::BufferHandle camera_block, rendergraph::TextureId color, rendergraph::TextureId depth, rendergraph::TextureId normals,
                 std::span<const rendergraph::ResourceUse> fog);
    [[nodiscard]] std::uint32_t frame() const noexcept { return frame_; }

private:
    static constexpr std::uint32_t kKeptFrames = 60;
    rhi::Device& device_;
    std::map<std::uint64_t, LitCamera> cameras_;
    ScreenKernel capture_, reduce_;
    rhi::OffFrameBuild build_;
    std::string error_;
    bool reported_ = false;
    std::uint32_t frame_ = 0;
};

}  // namespace jage::renderer
