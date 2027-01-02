// The null backend: every call validates and records, buffers and textures live in CPU memory; headless CI runs on it.
#include <atomic>
#include <cstring>
#include <algorithm>
#include <functional>
#include <unordered_set>
#include <utility>

#include "../common/device_base.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/platform/time.hpp"

namespace jage::rhi {
namespace {

struct NullBuffer : NamedDesc<BufferDesc> { std::vector<std::uint8_t> data; std::uint32_t bindless = kInvalidBindless; };
struct NullTexture : NamedDesc<TextureDesc> { std::vector<std::vector<std::uint8_t>> sub; std::uint32_t bindless = kInvalidBindless; std::uint64_t bytes = 0; bool swapchain = false; };
struct NullSampler { SamplerDesc desc; std::uint32_t bindless = kInvalidBindless; };
struct NullPipeline { std::uint64_t key = 0; bool compute = false; std::uint32_t push_bytes = 0; std::string name; std::vector<DeclaredParameterBuffer> declared_buffers; std::vector<DeclaredParameterTexture> declared_textures; bool made = true, listed = false; };
struct NullQueryPool { std::vector<std::uint64_t> values; };
struct NullSwapchain { SwapchainDesc desc; TextureHandle image; };

class NullShader final : public ShaderObject {
public:
    NullShader(ShaderStage s, std::uint64_t h, std::uint64_t content, std::span<const ShaderBinding> bindings) : stage_(s), hash_(h), content_(content), bindings_(bindings.begin(), bindings.end()) {
        for (const ShaderBinding& b : bindings) names_.emplace_back(b.name);
        for (std::size_t i = 0; i < bindings_.size(); ++i) bindings_[i].name = names_[i];
    }
    ShaderStage stage() const noexcept override { return stage_; }
    std::uint64_t code_hash() const noexcept override { return hash_; }
    std::uint64_t content_hash() const noexcept override { return content_; }
    std::span<const ShaderBinding> bindings() const noexcept { return bindings_; }
private:
    ShaderStage stage_;
    std::uint64_t hash_, content_;
    std::vector<ShaderBinding> bindings_;
    std::deque<std::string> names_;  // stable storage for the binding names
};

class NullDevice;

class NullCommandList final : public CommandList {
public:
    NullCommandList(NullDevice& d, QueueType q, std::string name) : device_(d), queue_(q), name_(std::move(name)) {}
    QueueType queue() const noexcept override { return queue_; }
    std::string_view name() const noexcept override { return name_; }
    void set_name(std::string_view name) override { name_.assign(name.data(), name.size()); }
    void begin() override;
    void end() override;
    void push_marker(std::string_view) override { ++markers_; }
    void pop_marker() override;
    void barrier(std::span<const TextureBarrier> textures, std::span<const BufferBarrier>) override;
    void begin_render_pass(const RenderPassDesc& desc) override;
    void end_render_pass() override;
    void set_pipeline(PipelineHandle p) override;
    void set_viewport(const Viewport&) override {}
    void set_scissor(const Rect&) override {}
    void set_stencil_reference(std::uint8_t) override {}
    void set_vertex_buffer(std::uint32_t, BufferHandle, std::uint64_t) override {}
    void set_index_buffer(BufferHandle, IndexType, std::uint64_t) override {}
    void push_constants(std::span<const std::uint8_t> data) override;
    void set_parameter_buffer(BindingKind kind, std::uint32_t slot, BufferHandle, std::uint64_t) override;
    void set_parameter_texture(BindingKind kind, std::uint32_t slot, TextureHandle texture, const TextureRange& range) override;
    void set_bindless_window(std::uint32_t textures, std::uint32_t buffers) override;
    void draw(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) override;
    void draw_indexed(std::uint32_t, std::uint32_t, std::uint32_t, std::int32_t, std::uint32_t) override;
    void draw_indirect(BufferHandle, std::uint64_t, std::uint32_t, std::uint32_t) override;
    void draw_indexed_indirect(BufferHandle, std::uint64_t, std::uint32_t, std::uint32_t) override;
    void draw_indexed_indirect_count(BufferHandle, std::uint32_t, BufferHandle, std::uint64_t, std::uint32_t) override;
    void begin_compute_pass(const ComputePassDesc& desc) override;
    void end_compute_pass() override;
    void dispatch(std::uint32_t, std::uint32_t, std::uint32_t) override;
    void dispatch_indirect(BufferHandle, std::uint64_t) override;
    void copy_buffer(BufferHandle src, std::uint64_t src_offset, BufferHandle dst, std::uint64_t dst_offset, std::uint64_t size) override;
    void copy_buffer_to_texture(BufferHandle src, std::uint64_t src_offset, std::uint32_t src_row_pitch, TextureHandle dst, const TextureRegion& region) override;
    void copy_texture_to_buffer(TextureHandle src, const TextureRegion& region, BufferHandle dst, std::uint64_t dst_offset, std::uint32_t dst_row_pitch) override;
    void copy_texture(TextureHandle src, const TextureRegion& src_region, TextureHandle dst, const TextureRegion& dst_region) override;
    bool capture_vertices(PipelineHandle pipeline, std::span<const BufferHandle> vertex_buffers, BufferHandle out, std::uint64_t out_offset, std::uint32_t first_vertex, std::uint32_t count) override;
    void write_timestamp(QueryPoolHandle pool, std::uint32_t index) override;

    void execute();
    std::uint32_t draws = 0, dispatches = 0;
    std::uint32_t render_encoders = 0, compute_encoders = 0, blit_encoders = 0;

private:
    void copy_run() { if (!blit_open_) { blit_open_ = true; ++blit_encoders; } }  // a run of copies is one encoder, as Metal's blit encoder
    bool check_declared_buffers(std::string_view call) const;
    bool blit_open_ = false;
    NullDevice& device_;
    QueueType queue_;
    std::string name_;
    std::vector<std::function<void()>> ops_;
    bool recording_ = false, in_render_ = false, in_compute_ = false;
    const NullPipeline* pipeline_ = nullptr;
    ParameterBufferTracker param_buffers_;
    std::uint32_t push_bytes_ = 0;
    // the subresource states this list's barriers set, per texture: a bind checks the bound range against them
    struct KnownStates { TextureHandle texture; std::vector<ResourceState> sub; };
    std::vector<KnownStates> known_;
    int markers_ = 0;
};

class NullDevice final : public DeviceBase {
public:
    explicit NullDevice(const DeviceDesc& desc) : DeviceBase(desc) {
        caps_.backend = Backend::Null;
        caps_.shader_code = ShaderCode::Spirv;
        caps_.device_name = "null";
        caps_.compute = false;
        if (desc.stand_in_facts != nullptr) {
            facts_ = *desc.stand_in_facts;
        } else {
            facts_ = heap_device_facts();
            facts_.gles = true;
            facts_.gl_version = 32;
            facts_.texture_units = 16;
            facts_.color_buffer_half_float = facts_.program_binaries = facts_.gpu_shader5 = facts_.indexed_samplers = true;
            facts_.webgpu = true;
            facts_.webgpu_textures = kWebGpuTextures;
            facts_.webgpu_samplers = kWebGpuSamplers;
            facts_.webgpu_storage_buffers = kWebGpuStorageBuffers;
            facts_.webgpu_bind_groups = kWebGpuBindGroups;
            facts_.webgpu_color_bytes = kWebGpuColorBytes;
        }
        if (!facts_.device_name.empty()) caps_.device_name = "null (" + facts_.device_name + ")";
        caps_.unified_memory = true;
        caps_.timestamps = true;
        if (desc.table && desc.table->capabilities.window_first > 0) {
            const auto& c = desc.table->capabilities;
            textures_idx_.reset(desc.bindless_textures, c.window_first, nullptr, c.window_handles, c.window_handles, c.window_first);
        } else textures_idx_.reset(desc.bindless_textures, desc.bindless_global, nullptr);
        texture_table_ = &textures_idx_;
        buffers_idx_.reset(desc.bindless_buffers, desc.bindless_global, nullptr);
        if (desc.table != nullptr) {
            table_ = std::make_unique<DeviceTable>(*desc.table);
            caps_ = table_->capabilities;
        }
        caps_.bindless_textures = textures_idx_.capacity();
        caps_.bindless_global = textures_idx_.global();
        samplers_idx_.reset(desc.bindless_samplers);
        cache_dir_ = pipeline_cache_folder("null");
    }
    ~NullDevice() override { drop_ahead(); }
    const Capabilities& capabilities() const noexcept override { return caps_; }
    Capabilities* class_capabilities() noexcept override { return &caps_; }
    std::span<const DeviceClass> runnable_classes() const noexcept override { return device_classes(); }
    DeviceClass native_class() const noexcept override { return strongest_class(facts_, device_classes()); }
    bool restrict_to_class(DeviceClass cls, std::string_view limit_profile, std::span<const std::string> off, std::string& error) override {
        if (table_ == nullptr) return DeviceBase::restrict_to_class(cls, limit_profile, off, error);
        if (cls != DeviceClass::None || !limit_profile.empty()) { error = "a device of a table takes no class and no limit profile"; return false; }
        for (const std::string& o : off)
            if (!turn_capability_off(caps_, o)) { error = "no capability " + o + " to turn off"; return false; }
        return true;
    }
    // every colour format is renderable, storage takes the formats every backend guarantees, depth formats are depth targets, compressed formats sample only
    bool supports_format_backend(Format format, std::uint32_t usage) const noexcept override {
        if (table_ != nullptr) {
            constexpr std::uint32_t kAsked = TextureUsage::Sampled | TextureUsage::SampledLinear | TextureUsage::Storage | TextureUsage::StorageRead | TextureUsage::RenderTarget | TextureUsage::DepthStencil;
            const std::uint32_t takes = table_->usages[static_cast<std::size_t>(format)];
            return takes != 0 && (usage & kAsked & ~takes) == 0;
        }
        if ((usage & TextureUsage::SampledLinear) != 0 && format_is_integer(format)) return false;
        if ((usage & TextureUsage::Storage) != 0 && !storage_floor(format, (usage & TextureUsage::StorageRead) != 0)) return false;
        return true;
    }

    BufferHandle create_buffer(const BufferDesc& desc, std::span<const std::uint8_t> initial) override {
        if (!check(desc.size > 0, "create_buffer: size is zero")) return {};
        if (!check(initial.empty() || initial.size() <= desc.size, "create_buffer: initial data larger than the buffer")) return {};
        if (!check(desc.size <= SIZE_MAX, "create_buffer: size exceeds this platform's address space")) return {};
        NullBuffer b;
        b.desc = desc;
        b.name = std::string(desc.name);
        b.desc.name = b.name;
        b.data.assign(static_cast<std::size_t>(desc.size), 0);
        if (!initial.empty()) std::memcpy(b.data.data(), initial.data(), initial.size());
        if (!initial.empty() && desc.memory == MemoryKind::Device) count_create_with_data(desc.name);
        if (desc.usage & BufferUsage::Bindless) b.bindless = buffers_idx_.allocate(BindlessResidency::Global);
        count_buffer_created();
        const std::uint64_t bytes = b.desc.size;
        const BufferHandle h{buffers_.allocate(std::move(b))};
        account_buffer_created(bytes);
        return h;
    }
    TextureHandle create_texture(const TextureDesc& desc, std::span<const std::uint8_t> initial) override { return create_texture_impl(desc, initial, false); }
    TextureHandle create_texture_impl(const TextureDesc& desc, std::span<const std::uint8_t> initial, bool swapchain) {
        if (!check(desc.width > 0 && desc.height > 0 && desc.mips > 0 && desc.layers > 0, "create_texture: empty extent")) return {};
        if (!check(desc.format != Format::Unknown, "create_texture: unknown format")) return {};
        if (!check((desc.usage & (TextureUsage::Storage | TextureUsage::StorageRead)) == 0 || supports_format(desc.format, desc.usage & (TextureUsage::Storage | TextureUsage::StorageRead)),
                   "create_texture: " + std::string(format_name(desc.format)) + " is not written by every device (manual 08, \"Storage textures\")")) return {};
        if (!check(transient_creation_valid(desc.usage, !initial.empty()), "create_texture: a Transient texture is a RenderTarget or DepthStencil attachment without initial bytes")) return {};
        if (!check_upload_state(desc)) return {};
        NullTexture t;
        t.desc = desc;
        t.name = std::string(desc.name);
        t.desc.name = t.name;
        t.swapchain = swapchain;
        t.bytes = swapchain ? 0 : computed_texture_bytes(desc);
        const std::uint32_t layers = desc.type == TextureType::TextureCube ? desc.layers * 6 : desc.layers;
        t.sub.resize(static_cast<std::size_t>(layers) * desc.mips);
        for (std::uint32_t l = 0; l < layers; ++l)
            for (std::uint32_t m = 0; m < desc.mips; ++m) { std::uint32_t pitch; t.sub[l * desc.mips + m].assign(static_cast<std::size_t>(mip_bytes(desc, m, pitch)), 0); }
        if (!initial.empty()) {
            if (!check(initial.size() <= t.sub[0].size(), "create_texture: initial data larger than mip 0")) return {};
            std::memcpy(t.sub[0].data(), initial.data(), initial.size());
            count_create_with_data(desc.name);
        }
        if (desc.usage & TextureUsage::Bindless) t.bindless = textures_idx_.allocate(desc.residency);
        const std::uint64_t bytes = t.bytes;
        const TextureHandle h{textures_.allocate(std::move(t))};
        if (!swapchain) account_texture_created(bytes);
        return h;
    }
    SamplerHandle create_sampler(const SamplerDesc& desc) override {
        NullSampler s;
        s.desc = desc;
        s.desc.name = {};
        s.bindless = samplers_idx_.allocate();
        return SamplerHandle{samplers_.allocate(std::move(s))};
    }
    std::unique_ptr<ShaderObject> create_shader(const ShaderDesc& desc) override {
        JAGE_PROFILE_ZONE("create_shader", "rhi");
        CompiledObject counted(desc);
        if (std::unique_ptr<ShaderObject> kept = take_ahead(desc, counted)) return kept;
        if (!check(!desc.code.empty(), "create_shader: empty code")) return nullptr;
        if (!check_parameter_buffers(desc.bindings, {}, "create_shader " + std::string(desc.name))) return nullptr;
        return std::make_unique<NullShader>(desc.stage, desc.code_hash, shader_content_hash(desc), desc.bindings);
    }
    PipelineHandle create_graphics_pipeline(const GraphicsPipelineDesc& desc) override {
        JAGE_PROFILE_ZONE("create_pipeline", "rhi");
        return counted_pipeline(!caps_.vertex_capture && refuse_capture_outputs(desc) ? PipelineHandle{} : make_graphics_pipeline(desc));
    }
    PipelineHandle create_compute_pipeline(const ComputePipelineDesc& desc) override {
        JAGE_PROFILE_ZONE("create_pipeline", "rhi");
        return counted_pipeline(make_compute_pipeline(desc));
    }
    bool make_listed(PipelineHandle h, const GraphicsPipelineDesc& desc) override { return make_listed_in(pipelines_, h, desc); }
    void unmake_listed(PipelineHandle h) override { unmake_listed_in(pipelines_, h, [](NullPipeline& p) { return std::exchange(p.made, false); }); }
    PipelineHandle make_graphics_pipeline(const GraphicsPipelineDesc& desc) {
        CompiledObject counted(desc);
        if (!check(desc.vertex != nullptr && desc.vertex->stage() == ShaderStage::Vertex, "create_graphics_pipeline: vertex shader missing or wrong stage")) return {};
        if (!check(desc.fragment == nullptr || desc.fragment->stage() == ShaderStage::Fragment, "create_graphics_pipeline: fragment shader has the wrong stage")) return {};
        if (!check(desc.color_count <= kMaxColorTargets, "create_graphics_pipeline: too many color targets")) return {};
        const auto* vs = static_cast<const NullShader*>(desc.vertex);
        const auto* fs = static_cast<const NullShader*>(desc.fragment);
        if (!check_parameter_buffers(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{}, "create_graphics_pipeline " + std::string(desc.name))) return {};
        const std::uint64_t key = pipeline_key(desc), listed = listed_pipeline_key(desc);
        const std::span<const ShaderBinding> fb = fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{};
        if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, ahead, desc.name, vs->bindings(), fb));
        bool only_listed = false;
        const bool made = !without_driver(desc, counted, only_listed);
        if (std::lock_guard lock(cache_mutex_); made && cached_.insert(key).second) count_pipeline_miss();
        return counted.made(PipelineHandle{pipelines_.allocate(NullPipeline{listed, false, push_block_bytes(vs->bindings(), fb), std::string(desc.name), declared_parameter_buffers(vs->bindings(), fb), declared_parameter_textures(vs->bindings(), fb), made, only_listed})});
    }
    PipelineHandle make_compute_pipeline(const ComputePipelineDesc& desc) {
        CompiledObject counted(desc);
        if (!check(desc.compute != nullptr && desc.compute->stage() == ShaderStage::Compute, "create_compute_pipeline: compute shader missing or wrong stage")) return {};
        const std::uint64_t key = pipeline_key(desc), listed = listed_pipeline_key(desc);
        const std::span<const ShaderBinding> cb = static_cast<const NullShader*>(desc.compute)->bindings();
        if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, ahead, desc.name, cb));
        if (std::lock_guard lock(cache_mutex_); cached_.insert(key).second) count_pipeline_miss();
        return counted.made(PipelineHandle{pipelines_.allocate(NullPipeline{listed, true, push_block_bytes(cb), std::string(desc.name), declared_parameter_buffers(cb), declared_parameter_textures(cb)})});
    }
    bool fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) override {
        NullBuffer* b = buffers_.get(h);
        if (!check_fill(b != nullptr ? &b->desc : nullptr, offset, bytes.size())) return false;
        std::memcpy(b->data.data() + offset, bytes.data(), bytes.size());
        uploads_.fills.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool clear_at_creation(TextureHandle h, ResourceState after) override {
        const NullTexture* t = textures_.get(h);
        if (!check_clear_at_creation(t != nullptr ? &t->desc : nullptr, after)) return false;
        std::lock_guard lock(clears_mutex_);
        pending_clears_.push_back(h);
        return true;
    }
    QueryPoolHandle create_query_pool(std::uint32_t timestamps) override {
        if (!check(timestamps > 0, "create_query_pool: zero timestamps")) return {};
        NullQueryPool p;
        p.values.assign(timestamps, 0);
        return QueryPoolHandle{pools_.allocate(std::move(p))};
    }
    void destroy(BufferHandle h) override {
        if (const NullBuffer* b = buffers_.retire(h)) { account_buffer_deferred(b->desc.size); defer(Deferred{Deferred::Buffer, h}); }
        else (void)check(false, "destroy: buffer handle is not alive");
    }
    void destroy(TextureHandle h) override {
        if (const NullTexture* t = textures_.retire(h)) { if (!t->swapchain) account_texture_deferred(t->bytes); defer(Deferred{Deferred::Texture, h}); }
        else (void)check(false, "destroy: texture handle is not alive");
    }
    void destroy(SamplerHandle h) override { if (samplers_.retire(h) != nullptr) defer(Deferred{Deferred::Sampler, h}); else (void)check(false, "destroy: sampler handle is not alive"); }
    void destroy(PipelineHandle h) override { if (pipelines_.retire(h) != nullptr) defer(Deferred{Deferred::Pipeline, h}); else (void)check(false, "destroy: pipeline handle is not alive"); }
    void destroy(QueryPoolHandle h) override { if (pools_.retire(h) != nullptr) defer(Deferred{Deferred::QueryPool, h}); else (void)check(false, "destroy: query pool handle is not alive"); }
    bool alive(BufferHandle h) const noexcept override { return buffers_.alive(h); }
    bool alive(TextureHandle h) const noexcept override { return textures_.alive(h); }
    bool alive(SamplerHandle h) const noexcept override { return samplers_.alive(h); }
    bool alive(PipelineHandle h) const noexcept override { return pipelines_.alive(h); }
    std::uint32_t bindless_index(BufferHandle h) const noexcept override { const NullBuffer* b = buffers_.get(h); return b != nullptr ? b->bindless : kInvalidBindless; }
    std::uint32_t bindless_index(TextureHandle h) const noexcept override { const NullTexture* t = textures_.get(h); return t != nullptr ? t->bindless : kInvalidBindless; }
    std::uint32_t bindless_index(SamplerHandle h) const noexcept override { const NullSampler* s = samplers_.get(h); return s != nullptr ? s->bindless : kInvalidBindless; }
    std::uint32_t bindless_alias(std::uint32_t index, std::uint32_t window) override { return textures_idx_.alias(index, window); }
    std::uint32_t bindless_free(std::uint32_t window) const noexcept override { return textures_idx_.free_in(window); }
    bool rebind_bindless(std::uint32_t index, TextureHandle to) override { return textures_idx_.rebind(index, bindless_index(to)); }
    std::uint32_t bindless_share(TextureHandle h, BindlessResidency residency) override { return textures_idx_.share(bindless_index(h), residency); }
    void bindless_unshare(std::uint32_t index) override { textures_idx_.release(index); }
    TextureDesc texture_desc(TextureHandle h) const noexcept override { const NullTexture* t = textures_.get(h); return t != nullptr ? t->desc : TextureDesc{}; }
    std::uint64_t buffer_size(BufferHandle h) const noexcept override { const NullBuffer* b = buffers_.get(h); return b != nullptr ? b->desc.size : 0; }
    void* map(BufferHandle h) override {
        NullBuffer* b = buffers_.get(h);
        if (!check(b != nullptr, "map: buffer handle is not alive")) return nullptr;
        if (!check(b->desc.memory != MemoryKind::Device, "map: device-local buffers are not mappable")) return nullptr;
        return b->data.data();
    }
    void unmap(BufferHandle) override {}

    CommandList* create_command_list(QueueType queue, std::string_view name) override {
        auto l = std::make_unique<NullCommandList>(*this, queue, std::string(name));
        CommandList* raw = l.get();
        std::lock_guard lock(lists_mutex_);
        lists_.push_back(std::move(l));
        return raw;
    }
    void destroy_command_list(CommandList* list) override {
        std::lock_guard lock(lists_mutex_);
        for (auto it = lists_.begin(); it != lists_.end(); ++it) if (it->get() == list) { lists_.erase(it); return; }
        (void)check(false, "destroy_command_list: unknown list");
    }
    std::uint64_t submit(QueueType queue, std::span<CommandList* const> lists) override {
        JAGE_PROFILE_ZONE("submit", "rhi");
        run_clears();
        for (CommandList* l : lists) {
            auto* nl = static_cast<NullCommandList*>(l);
            if (!check(nl->queue() == queue, "submit: a list recorded for another queue")) continue;
            nl->execute();
            stats_.draws += nl->draws;
            stats_.dispatches += nl->dispatches;
            stats_.render_encoders += nl->render_encoders;
            stats_.compute_encoders += nl->compute_encoders;
            stats_.blit_encoders += nl->blit_encoders;
            ++stats_.command_lists;
        }
        std::lock_guard lock(frame_mutex_);
        return completed_[static_cast<int>(queue)] = ++submitted_[static_cast<int>(queue)];
    }
    std::uint64_t completed_value(QueueType queue) const noexcept override { return completed_[static_cast<int>(queue)]; }
    std::uint64_t submitted_value(QueueType queue) const noexcept override { return static_cast<int>(queue) < 3 ? submitted_[static_cast<int>(queue)] : 0u; }
    void wait(QueueType, std::uint64_t) override { JAGE_PROFILE_ZONE("wait", "rhi"); }
    void queue_wait(QueueType, QueueType, std::uint64_t) override {}
    void wait_idle() override { run_clears(); }
    bool memory_bytes_computed() const noexcept override { return true; }
    std::uint64_t allocated_bytes() const noexcept override {
        const MemoryTotals t = memory_totals();
        return t.texture_bytes + t.buffer_bytes + t.deferred_bytes;
    }
    bool resolve_timestamps(QueryPoolHandle pool, std::span<std::uint64_t> out_ns) override {
        const NullQueryPool* p = pools_.get(pool);
        if (!check(p != nullptr, "resolve_timestamps: pool is not alive")) return false;
        const std::size_t n = std::min(out_ns.size(), p->values.size());
        std::memcpy(out_ns.data(), p->values.data(), n * sizeof(std::uint64_t));
        return true;
    }
    SwapchainHandle create_swapchain(const SwapchainDesc& desc) override {
        if (!check(desc.surface.sink == nullptr, "create_swapchain: the null device draws into no frame sink")) return {};
        NullSwapchain sc;
        sc.desc = desc;
        TextureDesc td;
        td.width = std::max(1u, desc.width);
        td.height = std::max(1u, desc.height);
        td.format = desc.format;
        td.usage = TextureUsage::RenderTarget | TextureUsage::CopySource;
        td.name = "swapchain";
        sc.image = create_texture_impl(td, {}, true);
        return SwapchainHandle{swapchains_.allocate(std::move(sc))};
    }
    void set_vsync_count(SwapchainHandle h, std::uint32_t count) override {
        NullSwapchain* sc = swapchains_.get(h);
        if (check(sc != nullptr, "set_vsync_count: not alive")) sc->desc.vsync_count = std::min(count, 4u);
    }
    std::uint32_t vsync_count(SwapchainHandle h) const noexcept override {
        const NullSwapchain* sc = swapchains_.get(h);
        return sc != nullptr ? sc->desc.vsync_count : 1;
    }
    void resize_swapchain(SwapchainHandle h, std::uint32_t width, std::uint32_t height) override {
        NullSwapchain* sc = swapchains_.get(h);
        if (!check(sc != nullptr, "resize_swapchain: not alive")) return;
        destroy(sc->image);
        sc->desc.width = width;
        sc->desc.height = height;
        TextureDesc td;
        td.width = std::max(1u, width);
        td.height = std::max(1u, height);
        td.format = sc->desc.format;
        td.usage = TextureUsage::RenderTarget | TextureUsage::CopySource;
        td.name = "swapchain";
        sc->image = create_texture_impl(td, {}, true);
    }
    void destroy_swapchain(SwapchainHandle h) override {
        NullSwapchain* sc = swapchains_.retire(h);
        if (!check(sc != nullptr, "destroy_swapchain: not alive")) return;
        destroy(sc->image);
        swapchains_.recycle(h);
    }
    TextureHandle acquire_image(SwapchainHandle h) override {
        JAGE_PROFILE_ZONE("acquire_image", "rhi");
        const NullSwapchain* sc = swapchains_.get(h);
        return sc != nullptr ? sc->image : TextureHandle{};
    }
    void present(SwapchainHandle) override { JAGE_PROFILE_ZONE("present", "rhi"); }
    void pipeline_cache_flush() override {}

    // used by the command list at execution time
    Pool<NullBuffer> buffers_;
    Pool<NullTexture> textures_;
    Pool<NullSampler> samplers_;
    Pool<NullPipeline> pipelines_;
    Pool<NullQueryPool> pools_;
    Pool<NullSwapchain> swapchains_;
    bool chk(bool ok, std::string_view what) const { return check(ok, what); }

protected:
    std::uint64_t made_key(PipelineHandle h) const noexcept override { const NullPipeline* p = pipelines_.get(h); return p != nullptr ? p->key : 0; }
    void each_memory_resource(MemoryVisitFn visit, void* ctx) const override {
        textures_.each_held([&](const NullTexture& t, bool alive) {
            if (!t.swapchain) visit(ctx, MemoryResourceEntry{t.name, t.bytes, 0, MemoryUse::Kind::Texture, !alive});
        });
        buffers_.each_held([&](const NullBuffer& b, bool alive) {
            visit(ctx, MemoryResourceEntry{b.name, b.desc.size, 0, MemoryUse::Kind::Buffer, !alive});
        });
    }
    void release_deferred(const Deferred& d) override {
        switch (d.kind) {
            case Deferred::Buffer: buffers_.recycle_with(d.handle, [&](NullBuffer& b) { account_buffer_retired(b.desc.size); buffers_idx_.release(b.bindless); }); break;
            case Deferred::Texture: textures_.recycle_with(d.handle, [&](NullTexture& t) { if (!t.swapchain) account_texture_retired(t.bytes); textures_idx_.release(t.bindless); }); break;
            case Deferred::Sampler: samplers_.recycle_with(d.handle, [&](NullSampler& s) { samplers_idx_.release(s.bindless); }); break;
            case Deferred::Pipeline: pipelines_.recycle(d.handle); break;
            case Deferred::QueryPool: pools_.recycle(d.handle); break;
            case Deferred::Backend: break;
        }
    }
    void flush_uploads() override { run_clears(); }

private:
    // The pending clears as one batch: the textures still alive hold zeros, under the lock so no submit reads one half cleared.
    void run_clears() {
        std::lock_guard lock(clears_mutex_);
        if (pending_clears_.empty()) return;
        for (const TextureHandle h : pending_clears_)
            if (NullTexture* t = textures_.get(h)) for (std::vector<std::uint8_t>& sub : t->sub) std::fill(sub.begin(), sub.end(), std::uint8_t{0});
        uploads_.clears.fetch_add(pending_clears_.size(), std::memory_order_relaxed);
        uploads_.batches.fetch_add(1, std::memory_order_relaxed);
        pending_clears_.clear();
    }
    std::mutex clears_mutex_;
    std::vector<TextureHandle> pending_clears_;  // under clears_mutex_
    std::unique_ptr<DeviceTable> table_;
    Capabilities caps_;
    BindlessTable textures_idx_, buffers_idx_;
    IndexAllocator samplers_idx_;
    std::mutex cache_mutex_;  // pipelines are made on worker threads too
    std::unordered_set<std::uint64_t> cached_;
    std::mutex lists_mutex_;
    std::vector<std::unique_ptr<NullCommandList>> lists_;
    std::uint64_t completed_[static_cast<int>(QueueType::Count)] = {};
    friend class NullCommandList;
};

void NullCommandList::begin() { known_.clear(); ops_.clear(); draws = dispatches = 0; render_encoders = compute_encoders = blit_encoders = 0; blit_open_ = false; recording_ = true; in_render_ = in_compute_ = false; pipeline_ = nullptr; param_buffers_.reset(); markers_ = 0; }
void NullCommandList::end() {
    (void)device_.chk(recording_, "end: list is not recording");
    (void)device_.chk(!in_render_ && !in_compute_, "end: a pass is still open");
    (void)device_.chk(markers_ == 0, "end: unbalanced markers");
    recording_ = false;
}
void NullCommandList::pop_marker() { if (device_.chk(markers_ > 0, "pop_marker without push")) --markers_; }
void NullCommandList::begin_render_pass(const RenderPassDesc& desc) {
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "begin_render_pass: not recording or a pass is open")) return;
    if (!device_.chk(desc.color_count <= kMaxColorTargets, "begin_render_pass: too many color targets")) return;
    // a colour attachment this list moved must be in RenderTarget at its mip and layer
    for (std::uint32_t i = 0; i < desc.color_count; ++i) {
        const NullTexture* t = device_.textures_.get(desc.colors[i].texture);
        const auto it = std::find_if(known_.begin(), known_.end(), [&](const KnownStates& k) { return k.texture == desc.colors[i].texture; });
        if (t == nullptr || it == known_.end()) continue;
        const std::uint32_t layer = t->desc.type == TextureType::Texture3D ? 0u : desc.colors[i].layer;
        const std::size_t at = std::size_t{layer} * t->desc.mips + desc.colors[i].mip;
        const ResourceState st = at < it->sub.size() ? it->sub[at] : ResourceState::Undefined;
        (void)device_.chk(st == ResourceState::Undefined || st == ResourceState::RenderTarget,
                          "begin_render_pass: mip " + std::to_string(desc.colors[i].mip) + " layer " + std::to_string(layer) + " of " + t->name + " is not in RenderTarget");
    }
    for (std::uint32_t i = 0; i < desc.color_count; ++i)
        if (const NullTexture* t = device_.textures_.get(desc.colors[i].texture); t != nullptr && !device_.chk(transient_attachment_valid(t->desc.usage, desc.colors[i].load, desc.colors[i].store), "begin_render_pass: a Transient attachment is neither loaded nor stored")) return;
    if (const NullTexture* t = device_.textures_.get(desc.depth.texture); t != nullptr && !device_.chk(transient_attachment_valid(t->desc.usage, desc.depth.load, desc.depth.store), "begin_render_pass: a Transient attachment is neither loaded nor stored")) return;
    in_render_ = true;
    blit_open_ = false;
    ++render_encoders;
    pipeline_ = nullptr;
    param_buffers_.reset();
    RenderPassDesc copy = desc;
    copy.name = {};
    ops_.push_back([this, copy] {
        for (std::uint32_t i = 0; i < copy.color_count; ++i) {
            NullTexture* t = device_.textures_.get(copy.colors[i].texture);
            if (t == nullptr || copy.colors[i].load != LoadOp::Clear) continue;
            const FormatInfo& fi = format_info(t->desc.format);
            if (fi.compressed || fi.depth) continue;
            auto& bytes = t->sub[copy.colors[i].layer * t->desc.mips + copy.colors[i].mip];
            std::uint8_t px[16] = {};
            const float* c = copy.colors[i].clear;
            auto u8 = [](float v) { return static_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
            switch (t->desc.format) {
                case Format::RGBA8Unorm: case Format::RGBA8Srgb: px[0] = u8(c[0]); px[1] = u8(c[1]); px[2] = u8(c[2]); px[3] = u8(c[3]); break;
                case Format::BGRA8Unorm: case Format::BGRA8Srgb: px[0] = u8(c[2]); px[1] = u8(c[1]); px[2] = u8(c[0]); px[3] = u8(c[3]); break;
                case Format::R8Unorm: px[0] = u8(c[0]); break;
                case Format::RGBA32Float: std::memcpy(px, c, 16); break;
                case Format::R32Float: std::memcpy(px, c, 4); break;
                default: break;
            }
            for (std::size_t o = 0; o + fi.bytes <= bytes.size(); o += fi.bytes) std::memcpy(bytes.data() + o, px, fi.bytes);
        }
        if (copy.depth.texture.valid() && copy.depth.load == LoadOp::Clear) {
            NullTexture* t = device_.textures_.get(copy.depth.texture);
            if (t != nullptr && t->desc.format == Format::D32Float) {
                auto& bytes = t->sub[0];
                for (std::size_t o = 0; o + 4 <= bytes.size(); o += 4) std::memcpy(bytes.data() + o, &copy.depth.clear_depth, 4);
            }
        }
        if (copy.timestamps.valid()) {
            NullQueryPool* p = device_.pools_.get(copy.timestamps);
            if (p != nullptr) {
                if (copy.timestamp_begin < p->values.size()) p->values[copy.timestamp_begin] = static_cast<std::uint64_t>(platform::monotonic_ns());
                if (copy.timestamp_end < p->values.size()) p->values[copy.timestamp_end] = static_cast<std::uint64_t>(platform::monotonic_ns());
            }
        }
    });
}
void NullCommandList::end_render_pass() {
    if (device_.chk(in_render_, "end_render_pass without begin")) { in_render_ = false; pipeline_ = nullptr; param_buffers_.reset(); }
}
void NullCommandList::set_pipeline(PipelineHandle p) {
    const NullPipeline* np = device_.pipelines_.get(p);
    if (!device_.chk(np != nullptr, "set_pipeline: pipeline is not alive")) return;
    if (!device_.chk(np->compute ? in_compute_ : in_render_, "set_pipeline: pipeline kind does not match the open pass")) return;
    pipeline_ = np;
    param_buffers_.reset();
    push_bytes_ = np->push_bytes;
}
void NullCommandList::push_constants(std::span<const std::uint8_t> data) {
    (void)device_.chk(data.size() <= kMaxPushConstantBytes, "push_constants: more than kMaxPushConstantBytes");
    if (!device_.chk(pipeline_ != nullptr, "push_constants: no pipeline set")) return;
    if (data.size() < push_bytes_) (void)device_.chk(false, short_push_message(data.size(), push_bytes_));
}
void NullCommandList::set_parameter_buffer(BindingKind kind, std::uint32_t slot, BufferHandle b, std::uint64_t) {
    if (slot == kNoParameterSlot) return;
    if (!device_.chk(slot < kParameterSlotLimit, "set_parameter_buffer: slot out of range")) return;
    if (!device_.chk(device_.buffers_.alive(b), "set_parameter_buffer: buffer is not alive")) return;
    param_buffers_.set(kind, slot);
}
bool NullCommandList::check_declared_buffers(std::string_view call) const {
    if (param_buffers_.refused()) return false;
    if (pipeline_ != nullptr && !pipeline_->made) return false;  // a proven pipeline draws nothing
    if (!device_.validation() || pipeline_ == nullptr) return true;
    const std::string err = param_buffers_.unset_error(call, pipeline_->name, pipeline_->declared_buffers);
    return err.empty() || device_.chk(false, err);
}
void NullCommandList::barrier(std::span<const TextureBarrier> textures, std::span<const BufferBarrier>) {
    for (const TextureBarrier& b : textures) {
        const NullTexture* t = device_.textures_.get(b.texture);
        TextureRange r;
        if (t == nullptr) continue;
        if (!resolve_range(t->desc, b.range, r)) { (void)device_.chk(false, "barrier: the range leaves the texture " + t->name); continue; }
        auto it = std::find_if(known_.begin(), known_.end(), [&](const KnownStates& k) { return k.texture == b.texture; });
        if (it == known_.end()) it = known_.insert(known_.end(), KnownStates{b.texture, std::vector<ResourceState>(std::size_t{t->desc.mips} * texture_layers(t->desc), ResourceState::Undefined)});
        for (std::uint32_t l = r.layer; l < r.layer + r.layers; ++l)
            for (std::uint32_t m = r.mip; m < r.mip + r.mips; ++m) it->sub[std::size_t{l} * t->desc.mips + m] = b.after;
    }
}
void NullCommandList::set_parameter_texture(BindingKind kind, std::uint32_t slot, TextureHandle texture, const TextureRange& range) {
    if (slot == kNoParameterSlot) return;
    if (!device_.chk(in_render_ || in_compute_, "set_parameter_texture outside a pass")) return;
    if (!device_.chk(slot < kParameterTextureSlotLimit, "set_parameter_texture: slot out of range")) return;
    const NullTexture* t = device_.textures_.get(texture);
    if (!device_.chk(t != nullptr, "set_parameter_texture: texture is not alive")) return;
    TextureRange r;
    if (!resolve_range(t->desc, range, r)) { (void)device_.chk(false, "set_parameter_texture: the range leaves the texture " + t->name); return; }
    if (pipeline_ != nullptr && !param_buffers_.texture(kind, slot, device_.check_texture_kind(pipeline_->name, pipeline_->declared_textures, kind, slot, t->desc, r))) return;
    if (const std::string error = parameter_texture_error(t->desc, kind, r); !error.empty()) { (void)device_.chk(false, error); return; }
    // a range this list moved must be in the state its binding reads or writes it in
    const auto it = std::find_if(known_.begin(), known_.end(), [&](const KnownStates& k) { return k.texture == texture; });
    if (it == known_.end()) return;
    for (std::uint32_t l = r.layer; l < r.layer + r.layers; ++l)
        for (std::uint32_t m = r.mip; m < r.mip + r.mips; ++m) {
            const ResourceState st = it->sub[std::size_t{l} * t->desc.mips + m];
            const bool ok = st == ResourceState::Undefined || (kind == BindingKind::StorageTexture ? st == ResourceState::ShaderWrite : st == ResourceState::ShaderRead || st == ResourceState::DepthRead);
            if (!device_.chk(ok, "set_parameter_texture: mip " + std::to_string(m) + " layer " + std::to_string(l) + " of " + t->name + " is not in the state its binding needs")) return;
        }
}
void NullCommandList::set_bindless_window(std::uint32_t textures, std::uint32_t buffers) {
    (void)device_.chk(recording_, "set_bindless_window: list is not recording");
    (void)device_.chk(textures < std::max(1u, device_.textures_idx_.windows()) && buffers < std::max(1u, device_.buffers_idx_.windows()), "set_bindless_window: window beyond the bindless table");
}
void NullCommandList::draw(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
    if (device_.chk(in_render_ && pipeline_ != nullptr, "draw: no render pass or pipeline") && check_declared_buffers("draw")) ++draws;
}
void NullCommandList::draw_indexed(std::uint32_t, std::uint32_t, std::uint32_t, std::int32_t, std::uint32_t) {
    if (device_.chk(in_render_ && pipeline_ != nullptr, "draw_indexed: no render pass or pipeline") && check_declared_buffers("draw_indexed")) ++draws;
}
void NullCommandList::draw_indirect(BufferHandle args, std::uint64_t, std::uint32_t, std::uint32_t) {
    if (device_.chk(in_render_ && pipeline_ != nullptr && device_.buffers_.alive(args), "draw_indirect: no render pass, pipeline or args") && check_declared_buffers("draw_indirect")) ++draws;
}
void NullCommandList::draw_indexed_indirect(BufferHandle args, std::uint64_t, std::uint32_t, std::uint32_t) {
    if (device_.chk(in_render_ && pipeline_ != nullptr && device_.buffers_.alive(args), "draw_indexed_indirect: no render pass, pipeline or args") && check_declared_buffers("draw_indexed_indirect")) ++draws;
}
void NullCommandList::draw_indexed_indirect_count(BufferHandle, std::uint32_t, BufferHandle, std::uint64_t, std::uint32_t) { (void)device_.chk(false, "draw_indexed_indirect_count: the Null device has no draw counts"); }
void NullCommandList::begin_compute_pass(const ComputePassDesc& desc) {
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "begin_compute_pass: not recording or a pass is open")) return;
    in_compute_ = true;
    blit_open_ = false;
    ++compute_encoders;
    pipeline_ = nullptr;
    param_buffers_.reset();
    const QueryPoolHandle pool = desc.timestamps;
    const std::uint32_t b = desc.timestamp_begin, e = desc.timestamp_end;
    ops_.push_back([this, pool, b, e] {
        NullQueryPool* p = device_.pools_.get(pool);
        if (p == nullptr) return;
        if (b < p->values.size()) p->values[b] = static_cast<std::uint64_t>(platform::monotonic_ns());
        if (e < p->values.size()) p->values[e] = static_cast<std::uint64_t>(platform::monotonic_ns());
    });
}
void NullCommandList::end_compute_pass() {
    if (device_.chk(in_compute_, "end_compute_pass without begin")) { in_compute_ = false; pipeline_ = nullptr; param_buffers_.reset(); }
}
void NullCommandList::dispatch(std::uint32_t, std::uint32_t, std::uint32_t) {
    if (device_.chk(in_compute_ && pipeline_ != nullptr, "dispatch: no compute pass or pipeline") && check_declared_buffers("dispatch")) ++dispatches;
}
void NullCommandList::dispatch_indirect(BufferHandle args, std::uint64_t) {
    if (device_.chk(in_compute_ && pipeline_ != nullptr && device_.buffers_.alive(args), "dispatch_indirect: no compute pass, pipeline or args") && check_declared_buffers("dispatch_indirect")) ++dispatches;
}
void NullCommandList::copy_buffer(BufferHandle src, std::uint64_t so, BufferHandle dst, std::uint64_t doff, std::uint64_t size) {
    if (!device_.chk(!in_render_ && !in_compute_, "copy_buffer inside a pass")) return;
    copy_run();
    ops_.push_back([this, src, so, dst, doff, size] {
        NullBuffer* s = device_.buffers_.get(src);
        NullBuffer* d = device_.buffers_.get(dst);
        if (!device_.chk(s != nullptr && d != nullptr, "copy_buffer: a buffer is not alive")) return;
        if (!device_.chk(so + size <= s->data.size() && doff + size <= d->data.size(), "copy_buffer: range out of bounds")) return;
        std::memmove(d->data.data() + doff, s->data.data() + so, static_cast<std::size_t>(size));
    });
}
void NullCommandList::copy_buffer_to_texture(BufferHandle src, std::uint64_t so, std::uint32_t pitch, TextureHandle dst, const TextureRegion& region) {
    if (!device_.chk(!in_render_ && !in_compute_, "copy_buffer_to_texture inside a pass")) return;
    copy_run();
    ops_.push_back([this, src, so, pitch, dst, region] {
        NullBuffer* s = device_.buffers_.get(src);
        NullTexture* t = device_.textures_.get(dst);
        if (!device_.chk(s != nullptr && t != nullptr, "copy_buffer_to_texture: a resource is not alive")) return;
        std::uint32_t w, h, depth, row;
        mip_extent(t->desc, region.mip, w, h, depth);
        (void)mip_bytes(t->desc, region.mip, row);
        // rows, columns and the origin in blocks for a compressed format
        const Format f = t->desc.format;
        const std::uint32_t rw = copy_columns(f, region.width == 0 ? w : region.width), rh = copy_rows(f, region.height == 0 ? h : region.height);
        const std::uint32_t bpp = format_info(f).bytes, ox = region.x / format_block_width(f), oy = region.y / format_block_height(f);
        auto& bytes = t->sub[region.layer * t->desc.mips + region.mip];
        for (std::uint32_t y = 0; y < rh; ++y) {
            const std::uint64_t sofs = so + static_cast<std::uint64_t>(y) * pitch;
            const std::uint64_t dofs = static_cast<std::uint64_t>(oy + y) * row + static_cast<std::uint64_t>(ox) * bpp;
            if (sofs + static_cast<std::uint64_t>(rw) * bpp > s->data.size() || dofs + static_cast<std::uint64_t>(rw) * bpp > bytes.size()) { (void)device_.chk(false, "copy_buffer_to_texture: out of bounds"); return; }
            std::memcpy(bytes.data() + dofs, s->data.data() + sofs, static_cast<std::size_t>(rw) * bpp);
        }
    });
}
void NullCommandList::copy_texture_to_buffer(TextureHandle src, const TextureRegion& region, BufferHandle dst, std::uint64_t doff, std::uint32_t pitch) {
    if (!device_.chk(!in_render_ && !in_compute_, "copy_texture_to_buffer inside a pass")) return;
    copy_run();
    ops_.push_back([this, src, region, dst, doff, pitch] {
        NullTexture* t = device_.textures_.get(src);
        NullBuffer* d = device_.buffers_.get(dst);
        if (!device_.chk(t != nullptr && d != nullptr, "copy_texture_to_buffer: a resource is not alive")) return;
        std::uint32_t w, h, depth, row;
        mip_extent(t->desc, region.mip, w, h, depth);
        (void)mip_bytes(t->desc, region.mip, row);
        const Format f = t->desc.format;
        const std::uint32_t rw = copy_columns(f, region.width == 0 ? w : region.width), rh = copy_rows(f, region.height == 0 ? h : region.height);
        const std::uint32_t bpp = format_info(f).bytes, ox = region.x / format_block_width(f), oy = region.y / format_block_height(f);
        const auto& bytes = t->sub[region.layer * t->desc.mips + region.mip];
        for (std::uint32_t y = 0; y < rh; ++y) {
            const std::uint64_t dofs = doff + static_cast<std::uint64_t>(y) * pitch;
            const std::uint64_t sofs = static_cast<std::uint64_t>(oy + y) * row + static_cast<std::uint64_t>(ox) * bpp;
            if (dofs + static_cast<std::uint64_t>(rw) * bpp > d->data.size() || sofs + static_cast<std::uint64_t>(rw) * bpp > bytes.size()) { (void)device_.chk(false, "copy_texture_to_buffer: out of bounds"); return; }
            std::memcpy(d->data.data() + dofs, bytes.data() + sofs, static_cast<std::size_t>(rw) * bpp);
        }
    });
}
void NullCommandList::copy_texture(TextureHandle src, const TextureRegion& sr, TextureHandle dst, const TextureRegion& dr) {
    if (!device_.chk(!in_render_ && !in_compute_, "copy_texture inside a pass")) return;
    copy_run();
    ops_.push_back([this, src, sr, dst, dr] {
        NullTexture* s = device_.textures_.get(src);
        NullTexture* d = device_.textures_.get(dst);
        if (!device_.chk(s != nullptr && d != nullptr && s->desc.format == d->desc.format, "copy_texture: resources not alive or formats differ")) return;
        std::uint32_t sw, sh, sd, srow, dw, dh, dd, drow;
        mip_extent(s->desc, sr.mip, sw, sh, sd); (void)mip_bytes(s->desc, sr.mip, srow);
        mip_extent(d->desc, dr.mip, dw, dh, dd); (void)mip_bytes(d->desc, dr.mip, drow);
        const Format f = s->desc.format;
        const std::uint32_t rw = copy_columns(f, sr.width == 0 ? sw : sr.width), rh = copy_rows(f, sr.height == 0 ? sh : sr.height);
        const std::uint32_t bpp = format_info(f).bytes, bw = format_block_width(f), bh = format_block_height(f);
        const auto& sb = s->sub[sr.layer * s->desc.mips + sr.mip];
        auto& db = d->sub[dr.layer * d->desc.mips + dr.mip];
        for (std::uint32_t y = 0; y < rh; ++y) {
            const std::uint64_t so = static_cast<std::uint64_t>(sr.y / bh + y) * srow + static_cast<std::uint64_t>(sr.x / bw) * bpp;
            const std::uint64_t dofs = static_cast<std::uint64_t>(dr.y / bh + y) * drow + static_cast<std::uint64_t>(dr.x / bw) * bpp;
            if (so + static_cast<std::uint64_t>(rw) * bpp > sb.size() || dofs + static_cast<std::uint64_t>(rw) * bpp > db.size()) { (void)device_.chk(false, "copy_texture: out of bounds"); return; }
            std::memcpy(db.data() + dofs, sb.data() + so, static_cast<std::size_t>(rw) * bpp);
        }
    });
}
bool NullCommandList::capture_vertices(PipelineHandle pipeline, std::span<const BufferHandle> vertex_buffers, BufferHandle out, std::uint64_t out_offset, std::uint32_t first_vertex, std::uint32_t count) {
    if (!device_.capabilities().vertex_capture) return CommandList::capture_vertices(pipeline, vertex_buffers, out, out_offset, first_vertex, count);
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "capture_vertices: outside recording or inside a pass")) return false;
    if (!device_.chk(device_.pipelines_.get(pipeline) != nullptr && device_.buffers_.get(out) != nullptr, "capture_vertices: pipeline or output buffer not alive")) return false;
    (void)vertex_buffers; (void)out_offset; (void)first_vertex; (void)count;
    return true;
}
void NullCommandList::write_timestamp(QueryPoolHandle pool, std::uint32_t index) {
    if (!device_.chk(!in_render_ && !in_compute_, "write_timestamp inside a pass; use the pass descriptors")) return;
    blit_open_ = false;
    ++blit_encoders;
    ops_.push_back([this, pool, index] {
        NullQueryPool* p = device_.pools_.get(pool);
        if (p != nullptr && index < p->values.size()) p->values[index] = static_cast<std::uint64_t>(platform::monotonic_ns());
    });
}
void NullCommandList::execute() {
    if (!device_.chk(!recording_, "submit: list is still recording")) return;
    for (auto& op : ops_) op();
}

}  // namespace

std::unique_ptr<Device> create_null_device(const DeviceDesc& desc) { return std::make_unique<NullDevice>(desc); }

}  // namespace jage::rhi
