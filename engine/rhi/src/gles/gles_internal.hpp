#pragma once
// The GL device's internals shared by its device and command list files.
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../common/device_base.hpp"
#include "device_gles.hpp"
#include "gl_api.hpp"
#include "gl_context.hpp"
#include "jage/rhi/gles.hpp"

namespace jage::rhi::gles {

struct GlFormat { GLenum internal = 0, format = 0, type = 0; };
// The GL triple of a format; internal 0 where OpenGL ES has none.
[[nodiscard]] GlFormat gl_format(Format f) noexcept;

struct GlBuffer : NamedDesc<BufferDesc> {
    GLuint name = 0;
    std::uint32_t bindless = kInvalidBindless;
    bool shadowed = false;              // keeps the CPU copy: Upload, Readback, Storage and Indirect buffers
    std::vector<std::uint8_t> shadow;   // map's memory; for storage buffers the source of their record texture
    // jage-gl only from here
    struct RecordWindow { std::uint64_t offset, version; GLuint texture; };
    std::vector<RecordWindow> records;  // the own record texture of each bound range
    std::uint64_t version = 1;                     // raised with every change of the shadow
    std::vector<std::array<std::uint64_t, 3>> changes;  // disjoint changed ranges by offset: {newest version that touched it, lo, hi}
    std::uint64_t changes_floor = 0;    // ranges of versions up to this one were dropped: a copy older than it is packed again whole
    std::uint64_t synced_submit = 0, synced_lo = 0, synced_hi = 0;  // an Upload buffer's bytes copied into its GL buffer in that submit
    std::uint64_t record_submit = 0;    // an Upload buffer's record texture was rewritten from its mapped bytes in that submit
    std::uint64_t record_from = 0;      // the lowest offset rewritten in record_submit
    bool shadow_stale = false;          // a GPU write without a CPU copy reached it
};

struct GlTexture : NamedDesc<TextureDesc> {
    GLuint name = 0, renderbuffer = 0;  // renderbuffer: a multisampled target
    GLenum target = 0;
    std::uint32_t bindless = kInvalidBindless;
    std::uint64_t allocated_bytes = 0;
    bool swapchain = false;
    GLint base_level = 0, max_level = -1;  // jage-gl: the range set for sampling; -1: not set yet
    std::uint32_t read_mips = 0;           // jage-gl: the mips the list's barriers left in ShaderRead or DepthRead
    std::uint32_t last_read = 0;           // jage-gl: the highest mip of the latest barrier into a read state
};

struct GlSampler { SamplerDesc desc; GLuint name = 0; std::uint32_t bindless = kInvalidBindless; };

// The units a program's samplers sit on, assigned at link: records, 2D, cube, array, 3D, then parameter textures.
struct UnitPlan {
    std::uint32_t records = 0;                     // 0 or 2: units 0 and 1
    std::array<std::uint32_t, kSlotTypes> base{};  // first unit of each slot type
    std::array<std::uint32_t, kSlotTypes> count{}; // the slot array's length
    std::array<std::uint32_t, kSlotTypes> live{};  // the leading units of it the linked program reads
    struct Param { std::uint32_t slot = 0, unit = 0; GLenum target = 0; };
    std::vector<Param> params;                     // parameter textures by their RHI slot
    std::uint32_t units = 0;                       // units in use
    bool slot_map = false, record_map = false;
};

struct GlProgram {
    GLuint name = 0;
    UnitPlan plan;
    std::uint32_t push_bytes = 0;
    std::array<std::uint32_t, kMaxParameterBuffers> block_bytes{};  // reflected size of each parameter constant buffer, 0: none
    std::uint32_t capture_stride = 0;
    std::vector<std::uint32_t> storage_slots;      // graphics: storage buffers read through the records; compute: storage buffers it writes
    std::vector<std::uint32_t> image_slots;        // compute: the image units it stores into
};

struct GlPipeline {
    mutable bool reported_overflow = false;
    bool first_overflow() const noexcept { return !std::atomic_ref<bool>(reported_overflow).exchange(true, std::memory_order_relaxed); }
    std::uint64_t key = 0;
    bool compute = false, alpha_coverage = false;
    std::shared_ptr<const GlProgram> program;
    GraphicsPipelineDesc desc;  // spans and pointers cleared; attributes and layouts below
    std::vector<VertexAttribute> attributes;
    std::vector<VertexBufferLayout> layouts;
    std::string name;
    std::vector<DeclaredParameterBuffer> declared_buffers;
    std::vector<DeclaredParameterTexture> declared_textures;
};

struct GlQueryPool {
    std::vector<GLuint> queries;
    std::vector<std::uint8_t> written;  // a counter wrote the query on jage-gl: only then is the name a query object
};

struct GlSwapchain {
    SwapchainDesc desc;
    GlSurface surface = nullptr;
    TextureHandle image;
    std::uint32_t vsync = 1;
    bool vsync_dirty = true;
    bool unreached_warned = false;  // a present that found no surface said so; reset by the next that reaches it
    std::int64_t present_ns = -1;
};

class GlesShader final : public ShaderObject {
public:
    GlesShader(const ShaderDesc& desc);
    ShaderStage stage() const noexcept override { return stage_; }
    std::uint64_t code_hash() const noexcept override { return hash_; }
    [[nodiscard]] const std::string& text() const noexcept { return text_; }
    [[nodiscard]] std::span<const ShaderBinding> bindings() const noexcept { return bindings_; }
    [[nodiscard]] std::string_view name() const noexcept { return name_; }
    // The name and, unless it is empty or "main", the entry: what the device's link lines call the stage.
    [[nodiscard]] std::string_view label() const noexcept { return label_; }

private:
    ShaderStage stage_;
    std::uint64_t hash_;
    std::string text_, name_, label_;
    std::vector<ShaderBinding> bindings_;
    std::deque<std::string> names_;
};

enum class Op : std::uint8_t {
    Barrier, Uses, BeginRender, EndRender, Pipeline, Viewport, Scissor, StencilRef, VertexBuffer, IndexBuffer, Push, ParamBuffer, ParamTexture, Window,
    Draw, DrawIndexed, DrawIndirect, DrawIndexedIndirect, BeginCompute, EndCompute, Dispatch, DispatchIndirect,
    CopyBuffer, CopyBufferToTexture, CopyTextureToBuffer, CopyTexture, Timestamp, Capture, PushMarker, PopMarker
};

// One recorded command; variable data sits in the list's side arrays at `first` for `count`.
struct Cmd {
    Op op = Op::Barrier;
    std::uint32_t a = 0, b = 0, c = 0, d = 0, e = 0;
    std::int32_t s = 0;
    std::uint64_t x = 0, y = 0, z = 0;
    std::uint32_t first = 0, count = 0;
    void* p0 = nullptr;  // the resources' records, held until jage-gl recycles them after the frames in flight
    void* p1 = nullptr;
    float f[6] = {};
    TextureRegion r0{}, r1{};
};

class GlesDevice;
// The GL device `device` is, null for any other device (one that forwards to a GL device included).
[[nodiscard]] const GlesDevice* live_gles(const Device& device) noexcept;

// What a list recorded; end() hands it to an immutable copy that submit posts, so the list records again while jage-gl replays.
struct GlesRecording {
    std::string list_name;
    std::vector<Cmd> cmds;
    std::vector<std::uint8_t> bytes;          // push blocks and marker names
    std::vector<RenderPassDesc> passes;
    std::vector<TextureBarrier> texture_barriers;
    std::vector<BufferBarrier> buffer_barriers;
    std::vector<TextureHandle> textures;      // use_resources
    std::vector<BufferHandle> buffers;        // capture_vertices' vertex buffers
};

class GlesCommandList final : public CommandList, private GlesRecording {
public:
    GlesCommandList(GlesDevice& device, QueueType queue, std::string name) : device_(device), queue_(queue), name_(std::move(name)) {}
    QueueType queue() const noexcept override { return queue_; }
    std::string_view name() const noexcept override { return name_; }
    void set_name(std::string_view name) override { name_.assign(name.data(), name.size()); }
    void begin() override;
    void end() override;
    void push_marker(std::string_view name) override;
    void pop_marker() override;
    void barrier(std::span<const TextureBarrier> textures, std::span<const BufferBarrier> buffers) override;
    void use_resources(std::span<const TextureHandle> textures, std::span<const BufferHandle> buffers) override;
    void begin_render_pass(const RenderPassDesc& desc) override;
    void end_render_pass() override;
    void set_pipeline(PipelineHandle pipeline) override;
    void set_viewport(const Viewport& vp) override;
    void set_scissor(const Rect& r) override;
    void set_stencil_reference(std::uint8_t ref) override;
    void set_vertex_buffer(std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) override;
    void set_index_buffer(BufferHandle buffer, IndexType type, std::uint64_t offset) override;
    void push_constants(std::span<const std::uint8_t> data) override;
    void set_parameter_buffer(BindingKind kind, std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) override;
    void set_parameter_texture(BindingKind kind, std::uint32_t slot, TextureHandle texture, const TextureRange& range) override;
    void set_bindless_window(std::uint32_t textures, std::uint32_t buffers) override;
    void draw(std::uint32_t vertices, std::uint32_t instances, std::uint32_t first_vertex, std::uint32_t first_instance) override;
    void draw_indexed(std::uint32_t indices, std::uint32_t instances, std::uint32_t first_index, std::int32_t vertex_offset, std::uint32_t first_instance) override;
    void draw_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) override;
    void draw_indexed_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) override;
    void draw_indexed_indirect_count(BufferHandle records, std::uint32_t first, BufferHandle ranges, std::uint64_t range_offset, std::uint32_t max_draws) override;
    void begin_compute_pass(const ComputePassDesc& desc) override;
    void end_compute_pass() override;
    void dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) override;
    void dispatch_indirect(BufferHandle args, std::uint64_t offset) override;
    void copy_buffer(BufferHandle src, std::uint64_t src_offset, BufferHandle dst, std::uint64_t dst_offset, std::uint64_t size) override;
    void copy_buffer_to_texture(BufferHandle src, std::uint64_t src_offset, std::uint32_t src_row_pitch, TextureHandle dst, const TextureRegion& region) override;
    void copy_texture_to_buffer(TextureHandle src, const TextureRegion& region, BufferHandle dst, std::uint64_t dst_offset, std::uint32_t dst_row_pitch) override;
    void copy_texture(TextureHandle src, const TextureRegion& src_region, TextureHandle dst, const TextureRegion& dst_region) override;
    void write_timestamp(QueryPoolHandle pool, std::uint32_t index) override;
    bool capture_vertices(PipelineHandle pipeline, std::span<const BufferHandle> vertex_buffers, BufferHandle out, std::uint64_t out_offset, std::uint32_t first_vertex, std::uint32_t count) override;

    [[nodiscard]] std::shared_ptr<const GlesRecording> recorded() const noexcept { return recorded_; }
    std::uint32_t draws = 0, dispatches = 0, render_encoders = 0, compute_encoders = 0, blit_encoders = 0;
    [[nodiscard]] bool recording() const noexcept { return recording_; }

private:
    bool draw_allowed(std::string_view call, std::uint32_t first_instance);
    bool check_slots(std::string_view call);
    bool check_declared_buffers(std::string_view call) const;
    void copy_run() { if (!blit_open_) { blit_open_ = true; ++blit_encoders; } }
    Cmd& add(Op op);
    GlesDevice& device_;
    QueueType queue_;
    std::string name_;
    bool recording_ = false, in_render_ = false, in_compute_ = false, blit_open_ = false;
    int markers_ = 0;
    const GlPipeline* pipeline_ = nullptr;
    ParameterBufferTracker param_buffers_;
    std::uint32_t push_bytes_ = 0;
    std::vector<TextureHandle> pending_uses_;  // declared for the next pass, or in the open pass
    std::vector<TextureHandle> pass_uses_;
    RenderPassDesc pass_{};
    std::uint32_t window_ = 0;
    struct ParamTex { std::uint32_t slot; TextureHandle texture; TextureRange range; };
    std::vector<ParamTex> param_textures_;
    struct KnownRead { TextureHandle texture; TextureRange range; };
    std::vector<KnownRead> reads_;  // the ranges this list's barriers moved into ShaderRead or DepthRead, newest last
    GlQueryPool* end_pool_ = nullptr;  // the open compute pass's end timestamp
    std::uint32_t end_index_ = kNoTimestamp;
    std::shared_ptr<const GlesRecording> recorded_;
};

// Uniform buffer binding points: the push block, the parameter constant buffers by slot, then the two table blocks.
constexpr GLuint kPushBinding = 0, kParameterBinding = 1, kSlotMapBinding = kParameterBinding + kMaxParameterBuffers, kRecordMapBinding = kSlotMapBinding + 1;

class GlesDevice final : public DeviceBase {
public:
    explicit GlesDevice(const DeviceDesc& desc);
    ~GlesDevice() override;
    [[nodiscard]] bool start(std::string& error);

    const Capabilities& capabilities() const noexcept override { return caps_; }
    bool supports_format_backend(Format format, std::uint32_t usage) const noexcept override;
    BufferHandle create_buffer(const BufferDesc& desc, std::span<const std::uint8_t> initial) override;
    TextureHandle create_texture(const TextureDesc& desc, std::span<const std::uint8_t> initial) override;
    bool fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    bool in_device_memory(BufferHandle h) const noexcept override { const GlBuffer* b = buffers_.get(h); return b != nullptr && b->desc.memory == MemoryKind::Device; }
    SamplerHandle create_sampler(const SamplerDesc& desc) override;
    std::unique_ptr<ShaderObject> create_shader(const ShaderDesc& desc) override;
    PipelineHandle create_graphics_pipeline(const GraphicsPipelineDesc& desc) override;
    PipelineHandle create_compute_pipeline(const ComputePipelineDesc& desc) override;
    QueryPoolHandle create_query_pool(std::uint32_t timestamps) override;
    void destroy(BufferHandle h) override;
    void destroy(TextureHandle h) override;
    void destroy(SamplerHandle h) override;
    void destroy(PipelineHandle h) override;
    void destroy(QueryPoolHandle h) override;
    bool alive(BufferHandle h) const noexcept override { return buffers_.alive(h); }
    bool alive(TextureHandle h) const noexcept override { return textures_.alive(h); }
    bool alive(SamplerHandle h) const noexcept override { return samplers_.alive(h); }
    bool alive(PipelineHandle h) const noexcept override { return pipelines_.alive(h); }
    std::uint32_t bindless_index(BufferHandle h) const noexcept override;
    std::uint32_t bindless_index(TextureHandle h) const noexcept override;
    std::uint32_t bindless_index(SamplerHandle h) const noexcept override;
    std::uint32_t bindless_alias(std::uint32_t index, std::uint32_t window) override { return textures_idx_.alias(index, window); }
    std::uint32_t bindless_alias_again(std::uint32_t index, std::uint32_t window) override { return textures_idx_.alias_again(index, window); }
    std::uint32_t bindless_free(std::uint32_t window) const noexcept override;
    bool rebind_bindless(std::uint32_t index, TextureHandle to) override;
    TextureDesc texture_desc(TextureHandle h) const noexcept override;
    std::uint64_t buffer_size(BufferHandle h) const noexcept override;
    void* map(BufferHandle h) override;
    void unmap(BufferHandle) override {}
    CommandList* create_command_list(QueueType queue, std::string_view name) override;
    void destroy_command_list(CommandList* list) override;
    std::uint64_t submit(QueueType queue, std::span<CommandList* const> lists) override;
    std::uint64_t completed_value(QueueType queue) const noexcept override { return completed_[static_cast<int>(queue)].load(std::memory_order_acquire); }
    std::uint64_t submitted_value(QueueType queue) const noexcept override;
    void wait(QueueType queue, std::uint64_t value) override;
    void queue_wait(QueueType, QueueType, std::uint64_t) override {}
    void wait_idle() override;
    bool clear_at_creation(TextureHandle texture, ResourceState after) override;
    std::string lost_reason() const override;
    bool memory_bytes_computed() const noexcept override { return true; }
    std::uint64_t allocated_bytes() const noexcept override { return allocated_.load(std::memory_order_relaxed); }
    bool resolve_timestamps(QueryPoolHandle pool, std::span<std::uint64_t> out_ns) override;
    SwapchainHandle create_swapchain(const SwapchainDesc& desc) override;
    void resize_swapchain(SwapchainHandle sc, std::uint32_t width, std::uint32_t height) override;
    void destroy_swapchain(SwapchainHandle sc) override;
    void set_vsync_count(SwapchainHandle sc, std::uint32_t count) override;
    std::uint32_t vsync_count(SwapchainHandle sc) const noexcept override;
    TextureHandle acquire_image(SwapchainHandle sc) override;
    void present(SwapchainHandle sc) override;
    bool set_present_time(SwapchainHandle sc, std::int64_t ns) override;
    void set_table_sampler(std::uint32_t texture_index, SamplerHandle sampler) override;
    void pipeline_cache_flush() override;
    [[nodiscard]] std::uint32_t compiles_at_once() const noexcept override;  // its link workers

    // for the command lists and the test accessors
    Pool<GlBuffer> buffers_;
    Pool<GlTexture> textures_;
    Pool<GlSampler> samplers_;
    Pool<GlPipeline> pipelines_;
    Pool<GlQueryPool> pools_;
    Pool<GlSwapchain> swapchains_;
    bool chk(bool ok, std::string_view what) const { return check(ok, what); }
    [[nodiscard]] GlTexture* table_texture(std::uint32_t index) const;  // the live texture a table index names, null when none
    // The table indices a pass that declared `t` reads it under while `window` is selected: its own when global or of that window, and its global aliases.
    void declared_indices(const GlTexture& t, std::uint32_t window, std::vector<std::uint32_t>& out) const;
    [[nodiscard]] std::uint32_t texture_windows() const noexcept { return textures_idx_.windows(); }
    [[nodiscard]] std::uint32_t window_entry(std::uint32_t window, std::uint32_t entry) const noexcept { return textures_idx_.window_base(window) + entry; }
    void count_skipped_draw() noexcept { skipped_draws_.fetch_add(1, std::memory_order_relaxed); }
    [[nodiscard]] GlesStats stats() const noexcept;
    [[nodiscard]] std::string indexed_failure() const;  // gles::indexed_form_failure
    [[nodiscard]] std::uint32_t bound_units(GlesUnit* out, std::uint32_t capacity) const noexcept;
    [[nodiscard]] std::uint32_t unit_texture(std::uint32_t unit, std::uint32_t type) const noexcept;
    void limit_uniform_blocks(std::uint32_t vertex, std::uint32_t fragment) noexcept;
    void mark_disjoint() noexcept;
    void mark_lost();
    // The counts of the graphics submission `fence`, or of every submission of device frame `frame` when `fence` is 0; `found`: all completed.
    [[nodiscard]] std::vector<PassBindingCounts> counts_of(std::uint64_t fence, std::uint64_t frame, BindingCounts& out, bool& found) const;
    [[nodiscard]] bool swapchain_pixels(SwapchainHandle sc, std::vector<std::uint8_t>& out, std::uint32_t& width, std::uint32_t& height);
    Capabilities caps_;
    bool es31_ = false;    // the gl31 or gl32 class: the 3.1 table is loaded
    bool indexed_ = false; // the gl32 class: texts of the glsl-es-indexed target

protected:
    Capabilities* class_capabilities() noexcept override { return &caps_; }
    std::span<const DeviceClass> runnable_classes() const noexcept override { return backend_classes(Backend::Gles); }
    DeviceClass native_class() const noexcept override { return indexed_ ? DeviceClass::Gl32 : es31_ ? DeviceClass::Gl31 : DeviceClass::Gl30; }
    void each_memory_resource(MemoryVisitFn visit, void* ctx) const override;
    void release_deferred(const Deferred& d) override;
    void flush_uploads() override;
    std::uint64_t made_key(PipelineHandle h) const noexcept override { const GlPipeline* p = pipelines_.get(h); return p != nullptr ? p->key : 0; }
    void submitted_values(std::uint64_t (&out)[static_cast<int>(QueueType::Count)]) override;

private:
    TextureHandle create_texture_impl(const TextureDesc& desc, std::span<const std::uint8_t> initial, bool swapchain);
    struct Impl;
    std::unique_ptr<Impl> impl_;
    BindlessTable textures_idx_, buffers_idx_;
    std::vector<std::uint64_t> texture_entries_;  // the texture table: each entry a handle's index and generation
    IndexAllocator samplers_idx_;
    std::atomic<std::uint64_t> completed_[static_cast<int>(QueueType::Count)] = {};
    std::atomic<std::uint64_t> allocated_{0}, skipped_draws_{0};
    core::MemoryDeviceSource memory_source_;  // the bytes of the device's own textures and buffers in core::memory_report
    std::mutex lists_mutex_;
    std::vector<std::unique_ptr<GlesCommandList>> lists_;
    friend struct Impl;
};

}  // namespace jage::rhi::gles
