#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::renderer::test {

// A half float's bits as a float (normals, subnormals, infinities and NaN).
[[nodiscard]] inline float half_bits(std::uint16_t h) noexcept {
    const std::uint32_t sign = (h >> 15) & 1u, exponent = (h >> 10) & 31u, mantissa = h & 1023u;
    float v = exponent == 0 ? std::ldexp(static_cast<float>(mantissa), -24) : exponent == 31 ? (mantissa == 0 ? INFINITY : NAN) : std::ldexp(static_cast<float>(mantissa | 1024u), static_cast<int>(exponent) - 25);
    return sign != 0 ? -v : v;
}

// A feature that copies the frame's resolved motion target into a buffer the case reads, before the post stack.
class VelocityReader final : public RendererFeature {
public:
    explicit VelocityReader(rhi::Device& device) : device_(device) {}
    ~VelocityReader() override { if (buffer_.valid()) device_.destroy(buffer_); }
    [[nodiscard]] std::string_view name() const noexcept override { return "velocity reader"; }
    [[nodiscard]] RenderPassEvent event() const noexcept override { return RenderPassEvent::BeforeRenderingPostProcessing; }
    [[nodiscard]] bool requires_velocity() const noexcept override { return true; }
    void record(FeatureFrame& frame) override {
        saw_velocity = frame.velocity.valid();
        if (!saw_velocity) return;
        width_ = frame.width;
        height_ = frame.height;
        channels_ = frame.graph.texture_desc(frame.velocity).format == rhi::Format::RGBA16Float ? 4u : 2u;
        pitch_ = rhi::texture_copy_pitch(width_ * 2 * channels_);
        if (buffer_.valid() && buffer_pitch_ != pitch_) { device_.wait_idle(); device_.destroy(buffer_); buffer_ = {}; }
        if (!buffer_.valid()) {
            buffer_pitch_ = pitch_;
            rhi::BufferDesc bd;
            bd.size = static_cast<std::uint64_t>(pitch_) * height_;
            bd.memory = rhi::MemoryKind::Readback;
            bd.usage = rhi::BufferUsage::CopyDest;
            buffer_ = device_.create_buffer(bd);
        }
        rendergraph::PassDesc p;
        p.name = "velocity-readback";
        p.queue = rhi::QueueType::Copy;
        p.reads = {rendergraph::ResourceUse{frame.velocity, rendergraph::Access::CopySource}};
        p.side_effects = true;
        const rendergraph::TextureId id = frame.velocity;
        const rhi::BufferHandle buffer = buffer_;
        const std::uint32_t pitch = pitch_;
        p.execute = [id, buffer, pitch](rendergraph::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(id), rhi::TextureRegion{}, buffer, 0, pitch); };
        (void)frame.graph.add_pass(std::move(p));
    }
    [[nodiscard]] std::uint32_t width() const noexcept { return width_; }
    // The last frame's motion in pixels per frame (x right, y down), two floats a pixel, rows top down.
    [[nodiscard]] std::vector<float> pixels() {
        std::vector<float> out;
        device_.wait_idle();
        const auto* bytes = buffer_.valid() ? static_cast<const std::uint8_t*>(device_.map(buffer_)) : nullptr;
        if (bytes == nullptr) return out;
        out.resize(static_cast<std::size_t>(width_) * height_ * 2);
        for (std::uint32_t y = 0; y < height_; ++y)
            for (std::uint32_t x = 0; x < width_; ++x) {
                std::uint16_t h[2];
                std::memcpy(h, bytes + static_cast<std::size_t>(y) * pitch_ + static_cast<std::size_t>(x) * 2 * channels_, 4);
                const std::size_t i = (static_cast<std::size_t>(y) * width_ + x) * 2;
                out[i] = half_bits(h[0]) * static_cast<float>(width_);
                out[i + 1] = half_bits(h[1]) * static_cast<float>(height_);
            }
        device_.unmap(buffer_);
        return out;
    }
    // A wide target's blue or alpha channel, rows top down.
    [[nodiscard]] std::vector<float> channel(std::uint32_t component) {
        std::vector<float> out;
        if (channels_ != 4 || component < 2 || component > 3) return out;
        device_.wait_idle();
        const auto* bytes = buffer_.valid() ? static_cast<const std::uint8_t*>(device_.map(buffer_)) : nullptr;
        if (bytes == nullptr) return out;
        out.resize(static_cast<std::size_t>(width_) * height_);
        for (std::uint32_t y = 0; y < height_; ++y)
            for (std::uint32_t x = 0; x < width_; ++x) {
                std::uint16_t h = 0;
                std::memcpy(&h, bytes + static_cast<std::size_t>(y) * pitch_ + static_cast<std::size_t>(x) * 8 + 2 * component, 2);
                out[static_cast<std::size_t>(y) * width_ + x] = half_bits(h);
            }
        device_.unmap(buffer_);
        return out;
    }
    [[nodiscard]] std::vector<float> marker() { return channel(2); }
    [[nodiscard]] std::vector<float> reactive() { return channel(3); }
    [[nodiscard]] std::uint32_t channels() const noexcept { return channels_; }
    bool saw_velocity = false;

private:
    rhi::Device& device_;
    rhi::BufferHandle buffer_;
    std::uint32_t width_ = 0, height_ = 0, pitch_ = 0, buffer_pitch_ = 0, channels_ = 2;
};

}  // namespace jage::renderer::test
