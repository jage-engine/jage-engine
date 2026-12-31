#pragma once
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/rendergraph/graph.hpp"
#include "jage/renderer/renderer.hpp"

namespace rn = jage::renderer;

namespace {
// A feature that copies the resolved linear depth into a buffer the case reads; by default between the opaques and the sky.
class DepthReader final : public rn::RendererFeature {
public:
    explicit DepthReader(jage::rhi::Device& device, rn::RenderPassEvent event = rn::RenderPassEvent::AfterRenderingOpaques) : device_(device), event_(event) {}
    ~DepthReader() override { if (buffer_.valid()) device_.destroy(buffer_); }
    [[nodiscard]] std::string_view name() const noexcept override { return "depth reader"; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return event_; }
    [[nodiscard]] bool requires_depth_normals() const noexcept override { return event_ == rn::RenderPassEvent::AfterRenderingPrePasses; }
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return !requires_depth_normals(); }
    [[nodiscard]] bool writes_camera_color() const noexcept override { return !requires_depth_normals(); }
    void record(rn::FeatureFrame& frame) override {
        const auto id = requires_depth_normals() ? frame.prepass_depth : frame.linear_depth;
        saw_depth = id.valid();
        saw_velocity = frame.velocity.valid();
        if (!saw_depth) return;
        width_ = frame.width;
        height_ = frame.height;
        pitch_ = jage::rhi::texture_copy_pitch(width_ * 4);
        if (!buffer_.valid()) {
            jage::rhi::BufferDesc bd;
            bd.size = static_cast<std::uint64_t>(pitch_) * height_;
            bd.memory = jage::rhi::MemoryKind::Readback;
            bd.usage = jage::rhi::BufferUsage::CopyDest;
            buffer_ = device_.create_buffer(bd);
        }
        jage::rendergraph::PassDesc p;
        p.name = "depth-readback";
        p.queue = jage::rhi::QueueType::Copy;
        p.reads = {jage::rendergraph::ResourceUse{id, jage::rendergraph::Access::CopySource}};
        p.side_effects = true;
        const jage::rhi::BufferHandle buffer = buffer_;
        const std::uint32_t pitch = pitch_;
        p.execute = [id, buffer, pitch](jage::rendergraph::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(id), jage::rhi::TextureRegion{}, buffer, 0, pitch); };
        (void)frame.graph.add_pass(std::move(p));
    }
    [[nodiscard]] jage::rhi::BufferHandle buffer() const noexcept { return buffer_; }  // for a device that answers read-backs later
    // The last frame's linear depth, row by row.
    [[nodiscard]] std::vector<float> depth() {
        std::vector<float> out;
        device_.wait_idle();
        const auto* bytes = buffer_.valid() ? static_cast<const std::uint8_t*>(device_.map(buffer_)) : nullptr;
        if (bytes == nullptr) return out;
        out.resize(static_cast<std::size_t>(width_) * height_);
        for (std::uint32_t y = 0; y < height_; ++y) std::memcpy(out.data() + static_cast<std::size_t>(y) * width_, bytes + static_cast<std::size_t>(y) * pitch_, width_ * 4u);
        device_.unmap(buffer_);
        return out;
    }
    bool saw_depth = false, saw_velocity = false;

private:
    jage::rhi::Device& device_;
    rn::RenderPassEvent event_;
    jage::rhi::BufferHandle buffer_;
    std::uint32_t width_ = 0, height_ = 0, pitch_ = 0;
};
}  // namespace
