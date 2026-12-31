#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/rendergraph/graph.hpp"

// The depth pyramid (manual 15, "Depth pyramid"): a view's depth reduced to its closest and farthest value per 2x2, built once per source.
namespace jage::renderer {

inline constexpr std::uint32_t kMaxDepthPyramidLevels = 16;
inline constexpr std::uint32_t kMaxDepthPyramidSize = 32768;  // per axis: 16 levels reach 1x1 and a size fits the 16 bits of DepthPyramidInfo
inline constexpr std::uint32_t kDepthPyramidTile = 8;  // texels per tile side of the buffer layout

// Level L is ceil(width / 2^L) x ceil(height / 2^L); its texel (x, y) covers level 0's texels [x 2^L, (x + 1) 2^L) on both axes.
struct DepthPyramidLevel {
    std::uint32_t width = 0, height = 0;
    std::uint32_t tiles_x = 0;                 // 8x8 tiles per row: texel (x, y) is float (y / 8 tiles_x + x / 8) 64 + (y % 8) 8 + x % 8 of a plane
    std::uint32_t offset_min = 0, offset_max = 0;  // the planes' first floats; level 0 has one plane for both
};
struct DepthPyramidLayout {
    std::uint32_t levels = 0;
    std::array<DepthPyramidLevel, kMaxDepthPyramidLevels> level{};
    std::uint64_t floats = 0;  // the buffer's size in floats
};
// No levels for a side above kMaxDepthPyramidSize.
[[nodiscard]] DepthPyramidLayout depth_pyramid_layout(std::uint32_t width, std::uint32_t height) noexcept;
// Hardware mip-chain layout for the fragment texture pyramid: level L is max(1, width >> L) x max(1, height >> L).
[[nodiscard]] DepthPyramidLayout depth_pyramid_texture_layout(std::uint32_t width, std::uint32_t height) noexcept;
[[nodiscard]] std::uint32_t depth_pyramid_texel(const DepthPyramidLevel& level, std::uint32_t x, std::uint32_t y) noexcept;  // within a plane
// The layout as the shaders read it (DepthPyramidInfo of depth_pyramid.slang): per level offset_min, offset_max, width | height << 16, tiles_x; then levels.
struct DepthPyramidInfo { std::uint32_t level[kMaxDepthPyramidLevels][4]; std::uint32_t count[4]; };
[[nodiscard]] DepthPyramidInfo depth_pyramid_info(const DepthPyramidLayout& layout) noexcept;
// The pyramid of a depth image on the CPU, in the buffer layout: the reference the GPU build is held to.
[[nodiscard]] std::vector<float> depth_pyramid_cpu(std::span<const float> depth, std::uint32_t width, std::uint32_t height);
// Min-depth mip chain on the CPU in the texture mip-chain layout (row-major per mip, concatenated).
[[nodiscard]] std::vector<float> depth_pyramid_texture_cpu(std::span<const float> depth, std::uint32_t width, std::uint32_t height);

// This frame's pyramid of one source: the depth-normals prepass's linear depth, or the occlusion prepass's depth at its sample count.
struct DepthPyramid {
    rendergraph::BufferId buffer;
    rendergraph::TextureId texture;
    rendergraph::TextureId source;
    rhi::Format texture_format = rhi::Format::Unknown;
    DepthPyramidLayout layout;
    [[nodiscard]] bool is_texture() const noexcept { return texture.valid(); }
    [[nodiscard]] bool valid() const noexcept { return buffer.valid() || texture.valid(); }
};

}  // namespace jage::renderer
