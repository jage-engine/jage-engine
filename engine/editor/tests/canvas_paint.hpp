#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "jage/editor/tool_canvas.hpp"

namespace jage::test {

// A tool's pass for the tests: texels from memory into the touched tiles of one map, or one colour over every map.
class CanvasPaint {
public:
    explicit CanvasPaint(rhi::Device& device) : device_(device) {}
    ~CanvasPaint() { for (const rhi::BufferHandle b : buffers_) device_.destroy(b); }
    CanvasPaint(const CanvasPaint&) = delete;
    CanvasPaint& operator=(const CanvasPaint&) = delete;

    [[nodiscard]] static editor::ToolCanvas::Pass fill(const editor::ToolCanvas& canvas, std::array<float, 4> colour) {
        return [&canvas, colour](rhi::CommandList& list, std::span<const editor::ToolCanvas::Tile>) {
            for (std::size_t m = 0; m < canvas.maps(); ++m) {
                rhi::RenderPassDesc pass;
                pass.name = "canvas-paint";
                pass.color_count = 1;
                pass.colors[0].texture = canvas.texture(m);
                for (std::size_t i = 0; i < 4; ++i) pass.colors[0].clear[i] = colour[i];
                list.begin_render_pass(pass);
                list.end_render_pass();
            }
        };
    }
    // The same texel over the tiles, or `texels` as the whole of a map that is one tile large.
    [[nodiscard]] editor::ToolCanvas::Pass stamp(const editor::ToolCanvas& canvas, std::vector<std::uint8_t> texels, std::uint32_t texel_bytes, std::size_t map = 0) {
        return [this, &canvas, texels = std::move(texels), texel_bytes, map](rhi::CommandList& list, std::span<const editor::ToolCanvas::Tile> tiles) {
            using State = rhi::ResourceState;
            const rhi::TextureBarrier in[] = {{canvas.texture(map), State::RenderTarget, State::CopyDest, {0, 1}}}, out[] = {{canvas.texture(map), State::CopyDest, State::RenderTarget, {0, 1}}};
            list.barrier(in, {});
            for (const editor::ToolCanvas::Tile& t : tiles) {
                const rhi::Rect r = canvas.texels(t);
                const std::uint32_t pitch = rhi::texture_copy_pitch(r.width * texel_bytes);
                const rhi::BufferHandle from = upload(std::uint64_t{pitch} * r.height);
                auto* const to = static_cast<std::uint8_t*>(device_.map(from));
                for (std::uint32_t y = 0; y < r.height; ++y)
                    for (std::uint32_t x = 0; x < r.width; ++x) {
                        const std::size_t at = texels.size() == texel_bytes ? 0 : (std::size_t{y} * r.width + x) * texel_bytes;
                        std::memcpy(to + std::size_t{y} * pitch + std::size_t{x} * texel_bytes, texels.data() + at, texel_bytes);
                    }
                device_.unmap(from);
                list.copy_buffer_to_texture(from, 0, pitch, canvas.texture(map), {0, 0, t.x * editor::ToolCanvas::kTile, t.y * editor::ToolCanvas::kTile, 0, r.width, r.height, 1});
            }
            list.barrier(out, {});
        };
    }
    [[nodiscard]] rhi::BufferHandle upload(std::uint64_t size) {
        rhi::BufferDesc d;
        d.size = size;
        d.memory = rhi::MemoryKind::Upload;
        d.usage = rhi::BufferUsage::CopySource;
        d.name = "canvas-paint";
        buffers_.push_back(device_.create_buffer(d));
        return buffers_.back();
    }

private:
    rhi::Device& device_;
    std::vector<rhi::BufferHandle> buffers_;
};

}  // namespace jage::test
