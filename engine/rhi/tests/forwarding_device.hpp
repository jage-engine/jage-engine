#pragma once
// A fake external backend: forwards every call to the null device and reports Backend::External with GLSL shader code.
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/rhi/rhi.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::rhi::testing {

class ForwardingDevice : public Device {
public:
    explicit ForwardingDevice(std::unique_ptr<Device> inner, std::string name) : inner_(std::move(inner)), caps_(inner_->capabilities()) {
        caps_.backend = Backend::External;
        caps_.shader_code = ShaderCode::Glsl;
        caps_.device_name = std::move(name);
    }
    const Capabilities& capabilities() const noexcept override { return caps_; }
    bool validation() const noexcept override { return inner_->validation(); }
    bool supports_format(Format f, std::uint32_t u) const noexcept override { return inner_->supports_format(f, u); }
    void begin_frame() override { inner_->begin_frame(); }
    void end_frame() override { inner_->end_frame(); }
    void reclaim_deferred() override { inner_->reclaim_deferred(); }
    std::uint64_t frame_index() const noexcept override { return inner_->frame_index(); }
    std::uint32_t frames_in_flight() const noexcept override { return inner_->frames_in_flight(); }
    bool in_frame() const noexcept override { return inner_->in_frame(); }
    FrameStats frame_stats() const noexcept override { return inner_->frame_stats(); }
    BufferHandle create_buffer(const BufferDesc& d, std::span<const std::uint8_t> i) override { return inner_->create_buffer(d, i); }
    TextureHandle create_texture(const TextureDesc& d, std::span<const std::uint8_t> i) override { return inner_->create_texture(d, i); }
    bool in_device_memory(BufferHandle h) const noexcept override { return inner_->in_device_memory(h); }
    bool fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) override { return inner_->fill_buffer(h, offset, bytes); }
    bool clear_at_creation(TextureHandle t, ResourceState after) override { return inner_->clear_at_creation(t, after); }
    SamplerHandle create_sampler(const SamplerDesc& d) override { return inner_->create_sampler(d); }
    std::unique_ptr<ShaderObject> create_shader(const ShaderDesc& d) override { return inner_->create_shader(d); }
    PipelineHandle create_graphics_pipeline(const GraphicsPipelineDesc& d) override { return inner_->create_graphics_pipeline(d); }
    PipelineHandle create_compute_pipeline(const ComputePipelineDesc& d) override { return inner_->create_compute_pipeline(d); }
    bool make_listed(PipelineHandle h, const GraphicsPipelineDesc& d) override { return inner_->make_listed(h, d); }
    void unmake_listed(PipelineHandle h) override { inner_->unmake_listed(h); }
    void keep_ahead(PipelineHandle h) override { inner_->keep_ahead(h); }
    void keep_ahead(const ShaderDesc& desc, std::unique_ptr<ShaderObject> shader) override { inner_->keep_ahead(desc, std::move(shader)); }
    std::size_t kept_ahead() const noexcept override { return inner_->kept_ahead(); }
    QueryPoolHandle create_query_pool(std::uint32_t n) override { return inner_->create_query_pool(n); }
    void destroy(BufferHandle h) override { inner_->destroy(h); }
    void destroy(TextureHandle h) override { inner_->destroy(h); }
    void destroy(SamplerHandle h) override { inner_->destroy(h); }
    void destroy(PipelineHandle h) override { inner_->destroy(h); }
    void destroy(QueryPoolHandle h) override { inner_->destroy(h); }
    bool alive(BufferHandle h) const noexcept override { return inner_->alive(h); }
    bool alive(TextureHandle h) const noexcept override { return inner_->alive(h); }
    bool alive(SamplerHandle h) const noexcept override { return inner_->alive(h); }
    bool alive(PipelineHandle h) const noexcept override { return inner_->alive(h); }
    std::uint32_t bindless_index(BufferHandle h) const noexcept override { return inner_->bindless_index(h); }
    std::uint32_t bindless_index(TextureHandle h) const noexcept override { return inner_->bindless_index(h); }
    std::uint32_t bindless_index(SamplerHandle h) const noexcept override { return inner_->bindless_index(h); }
    std::uint32_t bindless_alias(std::uint32_t index, std::uint32_t window) override { return inner_->bindless_alias(index, window); }
    std::uint32_t bindless_alias_again(std::uint32_t index, std::uint32_t window) override { return inner_->bindless_alias_again(index, window); }
    void bindless_unalias(std::uint32_t a) override { inner_->bindless_unalias(a); }
    void bindless_window_release(std::uint32_t w) override { inner_->bindless_window_release(w); }
    std::uint32_t bindless_free(std::uint32_t window) const noexcept override { return inner_->bindless_free(window); }
    bool rebind_bindless(std::uint32_t index, TextureHandle to) override { return inner_->rebind_bindless(index, to); }
    std::uint32_t bindless_share(TextureHandle h, BindlessResidency residency) override { return inner_->bindless_share(h, residency); }
    void bindless_unshare(std::uint32_t index) override { inner_->bindless_unshare(index); }
    TextureDesc texture_desc(TextureHandle h) const noexcept override { return inner_->texture_desc(h); }
    std::uint64_t buffer_size(BufferHandle h) const noexcept override { return inner_->buffer_size(h); }
    void* map(BufferHandle h) override { return inner_->map(h); }
    void unmap(BufferHandle h) override { inner_->unmap(h); }
    CommandList* create_command_list(QueueType q, std::string_view n) override { return inner_->create_command_list(q, n); }
    void destroy_command_list(CommandList* l) override { inner_->destroy_command_list(l); }
    std::uint64_t submit(QueueType q, std::span<CommandList* const> l) override { return inner_->submit(q, l); }
    SubmitState submit_state(QueueType q, std::uint64_t v) const noexcept override { return inner_->submit_state(q, v); }
    std::uint64_t completed_value(QueueType q) const noexcept override { return inner_->completed_value(q); }
    std::uint64_t submitted_value(QueueType q) const noexcept override { return inner_->submitted_value(q); }
    void wait(QueueType q, std::uint64_t v) override { inner_->wait(q, v); }
    void queue_wait(QueueType a, QueueType b, std::uint64_t v) override { inner_->queue_wait(a, b, v); }
    void wait_idle() override { inner_->wait_idle(); }
    std::uint64_t gpu_errors() const noexcept override { return inner_->gpu_errors(); }
    std::string lost_reason() const override { return inner_->lost_reason(); }
    GpuPauses gpu_pauses() const override { return inner_->gpu_pauses(); }
    bool takes_work() override { return inner_->takes_work(); }
    std::uint64_t gpu_recovery_errors() const noexcept override { return inner_->gpu_recovery_errors(); }
    std::uint64_t refused_submits() const noexcept override { return inner_->refused_submits(); }
    TimelineObjects timeline_objects() const override { return inner_->timeline_objects(); }
    std::vector<MemoryUse> memory_by_name() const override { return inner_->memory_by_name(); }
    MemoryTotals memory_totals() const noexcept override { return inner_->memory_totals(); }
    bool memory_bytes_computed() const noexcept override { return inner_->memory_bytes_computed(); }
    std::uint64_t allocated_bytes() const noexcept override { return inner_->allocated_bytes(); }
    std::optional<std::uint64_t> free_upload_memory() const noexcept override { return inner_->free_upload_memory(); }
    void set_frame_gpu_span_enabled(bool on) noexcept override { inner_->set_frame_gpu_span_enabled(on); }
    bool frame_gpu_span(std::uint64_t f, std::uint64_t& ns) const override { return inner_->frame_gpu_span(f, ns); }
    bool frame_gpu_span_empty(std::uint64_t frame) const override { return inner_->frame_gpu_span_empty(frame); }
    bool earlier_gpu_runs(std::uint64_t f, std::vector<GpuRun>& merged) const override { return inner_->earlier_gpu_runs(f, merged); }
    bool resolve_timestamps(QueryPoolHandle p, std::span<std::uint64_t> o) override { return inner_->resolve_timestamps(p, o); }
    SwapchainHandle create_swapchain(const SwapchainDesc& d) override { return inner_->create_swapchain(d); }
    SwapchainOutput swapchain_output(SwapchainHandle h) const override { return inner_->swapchain_output(h); }
    void resize_swapchain(SwapchainHandle s, std::uint32_t w, std::uint32_t h) override { inner_->resize_swapchain(s, w, h); }
    void set_vsync_count(SwapchainHandle s, std::uint32_t count) override { inner_->set_vsync_count(s, count); }
    std::uint32_t vsync_count(SwapchainHandle s) const noexcept override { return inner_->vsync_count(s); }
    void destroy_swapchain(SwapchainHandle s) override { inner_->destroy_swapchain(s); }
    TextureHandle acquire_image(SwapchainHandle s) override { return inner_->acquire_image(s); }
    std::uint32_t swapchain_quarter_turns(SwapchainHandle s) const noexcept override { return inner_->swapchain_quarter_turns(s); }
    void present(SwapchainHandle s) override { inner_->present(s); }
    std::string pipeline_cache_directory() const override { return inner_->pipeline_cache_directory(); }
    void pipeline_cache_flush() override { inner_->pipeline_cache_flush(); }

private:
    std::unique_ptr<Device> inner_;
    Capabilities caps_;
};

// A command list that forwards every call; its device hands out one around the inner device's list and submits `inner()`.
class ForwardingList : public CommandList {
public:
    explicit ForwardingList(CommandList& inner) : inner_(inner) {}
    [[nodiscard]] CommandList& inner() const noexcept { return inner_; }
    QueueType queue() const noexcept override { return inner_.queue(); }
    std::string_view name() const noexcept override { return inner_.name(); }
    void set_name(std::string_view n) override { inner_.set_name(n); }
    void begin() override { inner_.begin(); }
    void end() override { inner_.end(); }
    void push_marker(std::string_view n) override { inner_.push_marker(n); }
    void pop_marker() override { inner_.pop_marker(); }
    void barrier(std::span<const TextureBarrier> t, std::span<const BufferBarrier> b) override { inner_.barrier(t, b); }
    void use_resources(std::span<const TextureHandle> t, std::span<const BufferHandle> b) override { inner_.use_resources(t, b); }
    void begin_render_pass(const RenderPassDesc& d) override { inner_.begin_render_pass(d); }
    void end_render_pass() override { inner_.end_render_pass(); }
    void set_pipeline(PipelineHandle h) override { inner_.set_pipeline(h); }
    void set_viewport(const Viewport& v) override { inner_.set_viewport(v); }
    void set_scissor(const Rect& r) override { inner_.set_scissor(r); }
    void set_stencil_reference(std::uint8_t ref) override { inner_.set_stencil_reference(ref); }
    void set_vertex_buffer(std::uint32_t slot, BufferHandle b, std::uint64_t offset) override { inner_.set_vertex_buffer(slot, b, offset); }
    void set_index_buffer(BufferHandle b, IndexType t, std::uint64_t offset) override { inner_.set_index_buffer(b, t, offset); }
    void push_constants(std::span<const std::uint8_t> d) override { inner_.push_constants(d); }
    void set_parameter_buffer(BindingKind k, std::uint32_t slot, BufferHandle b, std::uint64_t offset) override { inner_.set_parameter_buffer(k, slot, b, offset); }
    void set_parameter_texture(BindingKind k, std::uint32_t slot, TextureHandle t, const TextureRange& r) override { inner_.set_parameter_texture(k, slot, t, r); }
    void set_bindless_window(std::uint32_t textures, std::uint32_t buffers) override { inner_.set_bindless_window(textures, buffers); }
    void draw(std::uint32_t v, std::uint32_t i, std::uint32_t fv, std::uint32_t fi) override { inner_.draw(v, i, fv, fi); }
    void draw_indexed(std::uint32_t n, std::uint32_t i, std::uint32_t first, std::int32_t offset, std::uint32_t fi) override { inner_.draw_indexed(n, i, first, offset, fi); }
    void draw_indirect(BufferHandle a, std::uint64_t offset, std::uint32_t n, std::uint32_t stride) override { inner_.draw_indirect(a, offset, n, stride); }
    void draw_indexed_indirect(BufferHandle a, std::uint64_t offset, std::uint32_t n, std::uint32_t stride) override { inner_.draw_indexed_indirect(a, offset, n, stride); }
    void draw_indexed_indirect_count(BufferHandle a, std::uint32_t first, BufferHandle ranges, std::uint64_t offset, std::uint32_t most) override { inner_.draw_indexed_indirect_count(a, first, ranges, offset, most); }
    void begin_compute_pass(const ComputePassDesc& d) override { inner_.begin_compute_pass(d); }
    void end_compute_pass() override { inner_.end_compute_pass(); }
    void dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) override { inner_.dispatch(x, y, z); }
    void dispatch_indirect(BufferHandle a, std::uint64_t offset) override { inner_.dispatch_indirect(a, offset); }
    void copy_buffer(BufferHandle s, std::uint64_t so, BufferHandle d, std::uint64_t at, std::uint64_t size) override { inner_.copy_buffer(s, so, d, at, size); }
    void copy_buffer_to_texture(BufferHandle s, std::uint64_t so, std::uint32_t pitch, TextureHandle d, const TextureRegion& r) override { inner_.copy_buffer_to_texture(s, so, pitch, d, r); }
    void copy_texture_to_buffer(TextureHandle s, const TextureRegion& r, BufferHandle d, std::uint64_t at, std::uint32_t pitch) override { inner_.copy_texture_to_buffer(s, r, d, at, pitch); }
    void copy_texture(TextureHandle s, const TextureRegion& sr, TextureHandle d, const TextureRegion& dr) override { inner_.copy_texture(s, sr, d, dr); }
    void write_timestamp(QueryPoolHandle p, std::uint32_t i) override { inner_.write_timestamp(p, i); }
    bool capture_vertices(PipelineHandle p, std::span<const BufferHandle> in, BufferHandle out, std::uint64_t at, std::uint32_t first, std::uint32_t n) override { return inner_.capture_vertices(p, in, out, at, first, n); }
    bool convert_external_image(TextureHandle i, TextureHandle t) override { return inner_.convert_external_image(i, t); }
    bool draw_external_image(TextureHandle i, std::span<const float, 8> uv) override { return inner_.draw_external_image(i, uv); }
    bool acquire_external_image(TextureHandle i) override { return inner_.acquire_external_image(i); }
    void release_external_image(TextureHandle i) override { inner_.release_external_image(i); }
    bool run_native(std::span<const NativeTexture> t, NativeCommandFn fn, void* user) override { return inner_.run_native(t, fn, user); }

private:
    CommandList& inner_;
};

// A factory for ExternalBackendDesc::create: the null backend behind the forwarding device.
inline std::unique_ptr<Device> create_forwarding_null_device(const DeviceDesc& desc) {
    DeviceDesc inner = desc;
    inner.backend = Backend::Null;
    inner.prefer_native = false;
    std::unique_ptr<Device> d = create_device(inner);
    if (d == nullptr) return nullptr;
    return std::make_unique<ForwardingDevice>(std::move(d), "forwarding-null");
}

}  // namespace jage::rhi::testing

JAGE_FP_STRICT_END
