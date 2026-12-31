// source: own, manual 15 "Renderer features"
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include "shader_internal.hpp"
#include "jage/renderer/renderer.hpp"

// What the passes over the prepass and the lit history share: ScreenFrame of screen_frame.slang, kept textures, compute kernels.
namespace jage::renderer {

void census_reflections(Renderer& renderer, const RenderSettings& settings);

struct ScreenFrameBlock {
    std::uint32_t size[4], grid[4], lit[4], lit_shape[4];
    float eye[4], forward[4], projection[4], anchor[4];
    float previous_eye[4], previous_forward[4], previous_projection[4];
    Mat4 world, view_projection, previous, previous_world;
    DepthPyramidInfo pyramid;
};
inline constexpr std::uint32_t kScreenHistory = 1u, kScreenLit = 2u, kScreenOrthographic = 4u;

struct KeptTexture {
    rhi::TextureHandle handle;
    rhi::ResourceState state = rhi::ResourceState::Undefined;
    std::uint32_t width = 0, height = 0;
    [[nodiscard]] bool create(rhi::Device& device, std::uint32_t w, std::uint32_t h, rhi::Format format, std::string_view name);
    void destroy(rhi::Device& device) noexcept;
    [[nodiscard]] rendergraph::TextureId import(rendergraph::Graph& graph, std::string_view name);
};

struct ScreenKernel {
    Renderer::Shader shader;
    rhi::PipelineHandle pipeline;
    [[nodiscard]] bool build(rhi::Device& device, std::string_view file, std::string_view entry, std::string& error);
    void constants(rendergraph::PassContext& ctx, std::string_view name, rendergraph::BufferId buffer) const;
    void constants(rendergraph::PassContext& ctx, std::string_view name, rhi::BufferHandle buffer) const;
    void storage(rendergraph::PassContext& ctx, std::string_view name, rhi::BufferHandle buffer) const;
    void read(rendergraph::PassContext& ctx, std::string_view name, rendergraph::TextureId texture) const;
    void write(rendergraph::PassContext& ctx, std::string_view name, rendergraph::TextureId texture) const;
    static void dispatch(rendergraph::PassContext& ctx, std::uint32_t width, std::uint32_t height) { ctx.list.dispatch((width + 7) / 8, (height + 7) / 8, 1); }
};

// A camera's lit history: the last frame's opaque colour without its fog and the view it was seen through.
struct LitCamera {
    std::array<KeptTexture, 4> lit, before;  // before: the last frame's at another size, read for the one frame that changes it
    std::uint32_t width = 0, height = 0, divider = 1, mips = 0;
    std::uint32_t before_size[4] = {0, 0, 0, 0};  // width, height, divider and mips of before
    [[nodiscard]] bool resized() const noexcept { return phase != 0 && before[0].width != 0; }
    void free(rhi::Device& device) noexcept { for (auto* set : {&lit, &before}) for (KeptTexture& t : *set) t.destroy(device); }
    std::uint32_t phase = 0;  // frames since the last cut
    std::uint32_t used = 0;   // the last frame that asked for it
    std::uint64_t world = 0;
    std::uint32_t epoch = 0;
    Mat4 raster, view_projection, camera;  // the last frame's
    schema::Vec3 origin{};
    float exposure = 1, far_plane = 1;
    [[nodiscard]] std::uint64_t bytes() const noexcept;
};

}  // namespace jage::renderer
