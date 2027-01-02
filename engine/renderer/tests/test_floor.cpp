#include "jage/renderer/ambient_occlusion_scene.hpp"
// Renderer floor forms (manual 15): float target fallbacks, texture depth pyramid, mean exposure, LDR forward form.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/depth_pyramid.hpp"
#include "jage/renderer/exposure.hpp"
#include "jage/assets/impostor.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/terrain/render.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "render_scene.hpp"
#include "jage/renderer/sky_tables.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/terrain/render.hpp"
#include "jage/test/jage_store_range.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "refusal.hpp"
#include "jage/water/render.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"

namespace rn = jage::renderer;
namespace r = jage::rhi;
namespace sc = jage::schema;
namespace js = jage::core::json;

namespace {

struct FloorMask {
    bool mask_compute = false;
    bool mask_compute_buffers = false;
    bool mask_indirect_draws = false;
    bool mask_hdr_targets = false;
    bool mask_storage_textures = false;
    bool deny_r32f_rt = false;
    bool deny_r16f_rt = false;
    bool deny_rg16f_rt = false;
    bool deny_rgba32f_rt = false;
    bool deny_rgba16f_rt = false;
    bool deny_rg11b10f_rt = false;
    bool deny_rgba32f_linear = false;
    std::uint32_t max_compute_storage_blocks = 0;
    std::uint32_t max_compute_image_uniforms = 0;
    std::uint32_t max_compute_invocations = 0;
    std::uint32_t max_compute_shared_bytes = 0;
};

// Forwarding RHI device that masks capabilities and render-target formats and counts any forbidden creation.
class MaskedDevice final : public r::Device {
public:
    MaskedDevice(std::unique_ptr<r::Device> inner, FloorMask mask) : inner_(std::move(inner)), mask_(mask), caps_(inner_->capabilities()) {
        if (mask_.mask_compute) caps_.compute = false;
        if (mask_.mask_compute_buffers) caps_.compute_buffers = false;
        if (mask_.mask_indirect_draws) caps_.indirect_draws = false;
        if (mask_.mask_hdr_targets || mask_.deny_rgba16f_rt) caps_.hdr_targets = false;
        if (mask_.mask_storage_textures) caps_.storage_textures = false;
        if (mask_.max_compute_storage_blocks > 0) caps_.max_compute_storage_blocks = std::min(caps_.max_compute_storage_blocks, mask_.max_compute_storage_blocks);
        if (mask_.max_compute_image_uniforms > 0) caps_.max_compute_image_uniforms = std::min(caps_.max_compute_image_uniforms, mask_.max_compute_image_uniforms);
        if (mask_.max_compute_invocations > 0) caps_.max_compute_invocations = std::min(caps_.max_compute_invocations, mask_.max_compute_invocations);
        if (mask_.max_compute_shared_bytes > 0) caps_.max_compute_shared_bytes = std::min(caps_.max_compute_shared_bytes, mask_.max_compute_shared_bytes);
    }

    [[nodiscard]] const r::Capabilities& capabilities() const noexcept override { return caps_; }
    [[nodiscard]] bool validation() const noexcept override { return inner_->validation(); }
    [[nodiscard]] bool supports_format(r::Format format, std::uint32_t texture_usage) const noexcept override {
        if ((texture_usage & r::TextureUsage::RenderTarget) != 0) {
            if (mask_.deny_r32f_rt && format == r::Format::R32Float) return false;
            if (mask_.deny_r16f_rt && format == r::Format::R16Float) return false;
            if (mask_.deny_rg16f_rt && format == r::Format::RG16Float) return false;
            if (mask_.deny_rgba32f_rt && format == r::Format::RGBA32Float) return false;
            if (mask_.deny_rgba16f_rt && format == r::Format::RGBA16Float) return false;
            if (mask_.deny_rg11b10f_rt && format == r::Format::RG11B10Float) return false;
        }
        if (mask_.deny_rgba32f_linear && format == r::Format::RGBA32Float && (texture_usage & r::TextureUsage::SampledLinear) != 0) return false;
        return inner_->supports_format(format, texture_usage);
    }

    void begin_frame() override { inner_->begin_frame(); }
    void end_frame() override { inner_->end_frame(); }
    void reclaim_deferred() override { inner_->reclaim_deferred(); }
    [[nodiscard]] std::uint64_t frame_index() const noexcept override { return inner_->frame_index(); }
    [[nodiscard]] std::uint32_t frames_in_flight() const noexcept override { return inner_->frames_in_flight(); }
    [[nodiscard]] r::FrameStats frame_stats() const noexcept override { return inner_->frame_stats(); }
    [[nodiscard]] r::UploadStats upload_stats() const noexcept override { return inner_->upload_stats(); }
    bool fill_buffer(r::BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) override { return inner_->fill_buffer(h, offset, bytes); }
    bool in_device_memory(r::BufferHandle h) const noexcept override { return inner_->in_device_memory(h); }
    void join_frame(std::uint64_t frame) noexcept override { inner_->join_frame(frame); }
    void count_ui_uploads(std::uint64_t bytes) noexcept override { inner_->count_ui_uploads(bytes); }
    void count_ui_image_copies(std::uint64_t bytes, std::uint32_t copies, std::uint32_t deferred, std::uint32_t skipped) noexcept override {
        inner_->count_ui_image_copies(bytes, copies, deferred, skipped);
    }

    bool fail_store = false;
    std::uint64_t store_largest = 0;
    std::uint32_t store_attempts = 0;
    void store_memory(std::uint64_t bytes) { caps_.device_memory = bytes; caps_.unified_memory = false; caps_.local_memory_budget = 0; }
    void d3d12_memory(bool unified, std::uint64_t budget = 0) { caps_.backend = r::Backend::D3D12; caps_.unified_memory = unified; caps_.local_memory_budget = budget; }
    [[nodiscard]] r::BufferHandle create_buffer(const r::BufferDesc& desc, std::span<const std::uint8_t> initial = {}) override {
        if (desc.name == "instance-store") {
            ++store_attempts;
            store_largest = std::max(store_largest, desc.size);
            if (fail_store) return {};
        }
        return inner_->create_buffer(desc, initial);
    }
    [[nodiscard]] r::TextureHandle create_texture(const r::TextureDesc& desc, std::span<const std::uint8_t> initial = {}) override {
        if ((desc.usage & r::TextureUsage::RenderTarget) != 0 && !supports_format(desc.format, desc.usage)) {
            forbidden_rts_.push_back(std::string(desc.name) + " (format " + std::to_string(static_cast<int>(desc.format)) + ")");
        }
        if ((desc.usage & r::TextureUsage::Storage) != 0 && !caps_.storage_textures) {
            forbidden_storage_.push_back(std::string(desc.name));
        }
        return inner_->create_texture(desc, initial);
    }
    [[nodiscard]] r::SamplerHandle create_sampler(const r::SamplerDesc& desc) override { return inner_->create_sampler(desc); }
    [[nodiscard]] std::unique_ptr<r::ShaderObject> create_shader(const r::ShaderDesc& desc) override { return inner_->create_shader(desc); }
    [[nodiscard]] r::PipelineHandle create_graphics_pipeline(const r::GraphicsPipelineDesc& desc) override {
        if (desc.name == "fullscreen-fsMain" && desc.color_formats[0] == r::Format::RGBA16Float) hdr_post_pipelines_.fetch_add(1, std::memory_order_relaxed);
        return inner_->create_graphics_pipeline(desc);
    }
    [[nodiscard]] r::PipelineHandle create_compute_pipeline(const r::ComputePipelineDesc& desc) override {
        ++compute_pipelines_;
        return inner_->create_compute_pipeline(desc);
    }
    void keep_ahead(r::PipelineHandle h) override { inner_->keep_ahead(h); }
    void keep_ahead(const r::ShaderDesc& desc, std::unique_ptr<r::ShaderObject> shader) override { inner_->keep_ahead(desc, std::move(shader)); }
    [[nodiscard]] std::size_t kept_ahead() const noexcept override { return inner_->kept_ahead(); }
    [[nodiscard]] r::QueryPoolHandle create_query_pool(std::uint32_t timestamps) override { return inner_->create_query_pool(timestamps); }
    bool clear_at_creation(r::TextureHandle texture, r::ResourceState after) override { return inner_->clear_at_creation(texture, after); }
    void destroy(r::BufferHandle h) override { inner_->destroy(h); }
    void destroy(r::TextureHandle h) override { inner_->destroy(h); }
    void destroy(r::SamplerHandle h) override { inner_->destroy(h); }
    void destroy(r::PipelineHandle h) override { inner_->destroy(h); }
    void destroy(r::QueryPoolHandle h) override { inner_->destroy(h); }

    [[nodiscard]] bool alive(r::BufferHandle h) const noexcept override { return inner_->alive(h); }
    [[nodiscard]] bool alive(r::TextureHandle h) const noexcept override { return inner_->alive(h); }
    [[nodiscard]] bool alive(r::SamplerHandle h) const noexcept override { return inner_->alive(h); }
    [[nodiscard]] bool alive(r::PipelineHandle h) const noexcept override { return inner_->alive(h); }
    [[nodiscard]] std::uint32_t bindless_index(r::BufferHandle h) const noexcept override { return inner_->bindless_index(h); }
    [[nodiscard]] std::uint32_t bindless_index(r::TextureHandle h) const noexcept override { return inner_->bindless_index(h); }
    [[nodiscard]] std::uint32_t bindless_index(r::SamplerHandle h) const noexcept override { return inner_->bindless_index(h); }
    [[nodiscard]] std::uint32_t bindless_alias(std::uint32_t index, std::uint32_t window) override { return inner_->bindless_alias(index, window); }
    [[nodiscard]] std::uint32_t bindless_alias_again(std::uint32_t index, std::uint32_t window) override { return inner_->bindless_alias_again(index, window); }
    void bindless_unalias(std::uint32_t a) override { inner_->bindless_unalias(a); }
    void bindless_window_release(std::uint32_t w) override { inner_->bindless_window_release(w); }
    [[nodiscard]] std::uint32_t bindless_free(std::uint32_t window) const noexcept override { return inner_->bindless_free(window); }
    [[nodiscard]] bool rebind_bindless(std::uint32_t index, r::TextureHandle to) override { return inner_->rebind_bindless(index, to); }
    [[nodiscard]] r::TextureDesc texture_desc(r::TextureHandle h) const noexcept override { return inner_->texture_desc(h); }
    [[nodiscard]] std::uint64_t buffer_size(r::BufferHandle h) const noexcept override { return inner_->buffer_size(h); }

    [[nodiscard]] void* map(r::BufferHandle h) override { return inner_->map(h); }
    void unmap(r::BufferHandle h) override { inner_->unmap(h); }

    [[nodiscard]] r::CommandList* create_command_list(r::QueueType queue, std::string_view name = {}) override { return inner_->create_command_list(queue, name); }
    void destroy_command_list(r::CommandList* list) override { inner_->destroy_command_list(list); }
    std::uint64_t submit(r::QueueType queue, std::span<r::CommandList* const> lists) override { return inner_->submit(queue, lists); }
    [[nodiscard]] std::uint64_t completed_value(r::QueueType queue) const noexcept override { return inner_->completed_value(queue); }
    [[nodiscard]] std::uint64_t submitted_value(r::QueueType queue) const noexcept override { return inner_->submitted_value(queue); }
    void wait(r::QueueType queue, std::uint64_t value) override { inner_->wait(queue, value); }
    void queue_wait(r::QueueType waiting, r::QueueType signaling, std::uint64_t value) override { inner_->queue_wait(waiting, signaling, value); }
    void wait_idle() override { inner_->wait_idle(); }
    [[nodiscard]] std::uint64_t gpu_errors() const noexcept override { return inner_->gpu_errors(); }
    [[nodiscard]] std::uint64_t gpu_recovery_errors() const noexcept override { return inner_->gpu_recovery_errors(); }
    [[nodiscard]] std::uint64_t refused_submits() const noexcept override { return inner_->refused_submits(); }
    [[nodiscard]] std::string lost_reason() const override { return inner_->lost_reason(); }
    [[nodiscard]] r::TimelineObjects timeline_objects() const override { return inner_->timeline_objects(); }
    [[nodiscard]] std::vector<r::MemoryUse> memory_by_name() const override { return inner_->memory_by_name(); }
    [[nodiscard]] std::uint64_t allocated_bytes() const noexcept override { return inner_->allocated_bytes(); }
    void set_frame_gpu_span_enabled(bool on) noexcept override { inner_->set_frame_gpu_span_enabled(on); }
    [[nodiscard]] bool frame_gpu_span(std::uint64_t frame, std::uint64_t& ns) const override { return inner_->frame_gpu_span(frame, ns); }
    [[nodiscard]] bool resolve_timestamps(r::QueryPoolHandle pool, std::span<std::uint64_t> out_ns) override { return inner_->resolve_timestamps(pool, out_ns); }

    [[nodiscard]] r::SwapchainHandle create_swapchain(const r::SwapchainDesc& desc) override { return inner_->create_swapchain(desc); }
    void resize_swapchain(r::SwapchainHandle sc, std::uint32_t width, std::uint32_t height) override { inner_->resize_swapchain(sc, width, height); }
    void destroy_swapchain(r::SwapchainHandle sc) override { inner_->destroy_swapchain(sc); }
    void set_vsync_count(r::SwapchainHandle sc, std::uint32_t count) override { inner_->set_vsync_count(sc, count); }
    [[nodiscard]] std::uint32_t vsync_count(r::SwapchainHandle sc) const noexcept override { return inner_->vsync_count(sc); }
    [[nodiscard]] r::TextureHandle acquire_image(r::SwapchainHandle sc) override { return inner_->acquire_image(sc); }
    [[nodiscard]] std::uint32_t swapchain_quarter_turns(r::SwapchainHandle sc) const noexcept override { return inner_->swapchain_quarter_turns(sc); }
    void present(r::SwapchainHandle sc) override { inner_->present(sc); }
    [[nodiscard]] bool set_present_time(r::SwapchainHandle sc, std::int64_t ns) override { return inner_->set_present_time(sc, ns); }

    [[nodiscard]] bool supports_external_images() const noexcept override { return inner_->supports_external_images(); }
    [[nodiscard]] r::TextureHandle import_external_image(void* buffer, r::ExternalImageInfo& info) override { return inner_->import_external_image(buffer, info); }
    void release_external_images() override { inner_->release_external_images(); }
    [[nodiscard]] r::ExternalImageStats external_image_stats() const noexcept override { return inner_->external_image_stats(); }
    void prepare_external_image_draw(r::Format color, std::uint32_t samples) override { inner_->prepare_external_image_draw(color, samples); }
    void set_table_sampler(std::uint32_t texture_index, r::SamplerHandle sampler) override { inner_->set_table_sampler(texture_index, sampler); }

    [[nodiscard]] std::string pipeline_cache_directory() const override { return inner_->pipeline_cache_directory(); }
    void pipeline_cache_flush() override { inner_->pipeline_cache_flush(); }

    [[nodiscard]] const std::vector<std::string>& forbidden_rts() const noexcept { return forbidden_rts_; }
    [[nodiscard]] const std::vector<std::string>& forbidden_storage() const noexcept { return forbidden_storage_; }
    [[nodiscard]] std::uint32_t compute_pipelines() const noexcept { return compute_pipelines_; }
    [[nodiscard]] std::uint32_t hdr_post_pipelines() const noexcept { return hdr_post_pipelines_.load(std::memory_order_relaxed); }
    void reset_counters() noexcept { compute_pipelines_ = 0; forbidden_rts_.clear(); forbidden_storage_.clear(); }

private:
    std::unique_ptr<r::Device> inner_;
    FloorMask mask_;
    r::Capabilities caps_;
    std::vector<std::string> forbidden_rts_;
    std::vector<std::string> forbidden_storage_;
    std::uint32_t compute_pipelines_ = 0;
    std::atomic<std::uint32_t> hdr_post_pipelines_{0};
};

struct JobsGuard {
    JobsGuard() { if (!jage::jobs::started()) jage::jobs::start(); }
    ~JobsGuard() { if (jage::jobs::started()) jage::jobs::stop(); }
};

std::unique_ptr<MaskedDevice> make_masked(FloorMask mask, const char* name) {
    auto raw = jage::test::try_create_native_device(name, false);
    if (raw == nullptr) return nullptr;
    return std::make_unique<MaskedDevice>(std::move(raw), mask);
}

double mean_rgb_diff(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) {
    if (a.size() != b.size() || a.empty()) return 255.0;
    double sum = 0;
    const std::size_t pixels = a.size() / 4;
    for (std::size_t i = 0; i < pixels; ++i) {
        for (int c = 0; c < 3; ++c) sum += std::fabs(static_cast<double>(a[i * 4 + static_cast<std::size_t>(c)]) - static_cast<double>(b[i * 4 + static_cast<std::size_t>(c)]));
    }
    return sum / static_cast<double>(pixels * 3);
}

std::string join_strings(const std::vector<std::string>& v) {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) { if (i != 0) out += ", "; out += v[i]; }
    return out;
}

struct WarningCapture {
    std::vector<std::string> warnings;
    WarningCapture() {
        jage::core::set_diagnostic_listener(
            [](const jage::core::Diagnostic& d, void* user, void*) {
                if (d.severity == jage::core::Severity::Warning) static_cast<WarningCapture*>(user)->warnings.emplace_back(d.message);
            },
            this, nullptr);
    }
    ~WarningCapture() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
};

void check_msg(bool cond, const std::string& msg, std::source_location where = std::source_location::current()) {
    jage::test::check(cond, msg, where);
}

}  // namespace

struct OffFramePost { bool arrived = false; std::uint32_t post_passes = 0, hdr_post_pipelines = 0; bool exposure_mean = false; };

// A fresh renderer in play with its pipelines made off the frame: the frames until the post passes arrive, bounded in time, not in frames.
OffFramePost off_frame_post(MaskedDevice& dev, const rn::RenderSettings& settings, std::uint32_t want_passes, bool want_mean) {
    OffFramePost out;
    rn::Renderer renderer(dev);
    std::string error;
    check_msg(renderer.init(error), "off-frame renderer.init: " + error);
    jage::ecs::World world;
    rn::TestScene scene;
    check_msg(rn::build_test_scene(renderer, world, scene, error), "off-frame build_test_scene: " + error);
    world.get<rn::Camera>(scene.camera)->post_processing = true;
    world.get<rn::Camera>(scene.camera)->exposure_mode = settings.auto_exposure ? rn::ExposureMode::Auto : rn::ExposureMode::Fixed;
    world.advance_tick();
    const std::uint32_t hdr_before = dev.hdr_post_pipelines();
    renderer.set_threaded_pipelines(true, 0, 0);
    std::vector<std::uint8_t> rgba;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (std::chrono::steady_clock::now() < deadline) {
        check_msg(renderer.render_to_image(world, settings, rgba, error), "off-frame render: " + error);
        out.post_passes = renderer.stats().post_passes;
        out.exposure_mean = renderer.stats().exposure_mean;
        if (out.post_passes >= want_passes && (!want_mean || out.exposure_mean)) { out.arrived = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    renderer.set_threaded_pipelines(false);
    out.hdr_post_pipelines = dev.hdr_post_pipelines() - hdr_before;
    return out;
}

JAGE_TEST(floor, floor_no_float_no_compute_renders_scene) {
    JobsGuard jobs;
    FloorMask mask;
    mask.mask_compute = true;
    mask.mask_compute_buffers = true;
    mask.mask_indirect_draws = true;
    mask.mask_hdr_targets = true;
    mask.mask_storage_textures = true;
    mask.deny_r32f_rt = true;
    mask.deny_r16f_rt = true;
    mask.deny_rg16f_rt = true;
    mask.deny_rgba32f_rt = true;
    mask.deny_rgba16f_rt = true;
    mask.deny_rg11b10f_rt = true;
    mask.deny_rgba32f_linear = true;
    auto dev = make_masked(mask, "floor-all-off");
    if (!jage::test::require_graphics_device(dev, "floor_no_float_no_compute_renders_scene")) return;

    rn::Renderer renderer(*dev);
    std::string error;
    check_msg(renderer.init(error), "renderer.init: " + error);
    JAGE_CHECK(dev->compute_pipelines() == 0u);
    check_msg(dev->forbidden_rts().empty(), "forbidden render targets on init: " + join_strings(dev->forbidden_rts()));

    jage::ecs::World world;
    rn::TestScene scene;
    check_msg(rn::build_test_scene(renderer, world, scene, error), "build_test_scene: " + error);

    rn::AmbientOcclusionSettings ao_cfg;
    ao_cfg.max_form = rn::AmbientOcclusionForm::Full;
    auto ao = std::make_unique<rn::AmbientOcclusionFeature>(ao_cfg);
    rn::AmbientOcclusionFeature* ao_ptr = ao.get();
    renderer.add_feature(std::move(ao));

    WarningCapture cap;

    rn::QualityRequest req;
    req.tier = "low";
    req.capabilities = &dev->capabilities();
    const rn::QualityResolution qres = rn::resolve_quality(req);
    JAGE_CHECK(!qres.settings.scene_hdr);
    JAGE_CHECK(qres.settings.exposure_metering == rn::ExposureMeteringMode::Mean);
    JAGE_CHECK(qres.settings.cull_stage == rn::CullStage::Cpu);
    JAGE_CHECK(qres.settings.occlusion == rn::Occlusion::Off);
    JAGE_CHECK(!qres.settings.sky_gpu_tables);
    JAGE_CHECK(qres.settings.scene_clipmap == rn::SceneClipmapTier::Off);
    JAGE_CHECK(!qres.settings.indirect);

    rn::RenderSettings s = rn::test_scene_settings();
    s.scene_hdr = qres.settings.scene_hdr;
    s.exposure_metering = qres.settings.exposure_metering;
    s.cull_stage = qres.settings.cull_stage;
    s.occlusion = qres.settings.occlusion;
    s.sky_gpu_tables = qres.settings.sky_gpu_tables;
    s.scene_clipmap = qres.settings.scene_clipmap;
    s.indirect = qres.settings.indirect;
    s.ambient_occlusion = rn::AmbientOcclusionForm::Full;
    s.contact_shadows = rn::ContactShadowsTier::High;
    s.shadows = true;
    s.post = true;
    s.aa_method = rn::AaMethod::Fxaa;
    s.auto_exposure = true;
    world.get<rn::Camera>(scene.camera)->post_processing = true;
    world.advance_tick();

    std::vector<std::uint8_t> rgba;
    const bool ok = renderer.render_to_image(world, s, rgba, error);
    check_msg(ok, "render_to_image: " + error);
    JAGE_CHECK(dev->gpu_errors() == 0u);
    JAGE_CHECK(dev->compute_pipelines() == 0u);
    check_msg(dev->forbidden_rts().empty(), "forbidden render targets on render: " + join_strings(dev->forbidden_rts()));
    JAGE_CHECK(renderer.stats().shadow_atlas_format == r::Format::RGBA8Unorm);
    JAGE_CHECK(renderer.stats().probe_atlas_format == r::Format::RGBA8Srgb);
    JAGE_CHECK(!renderer.stats().scene_hdr);
    JAGE_CHECK(renderer.stats().post_passes == 1u);
    JAGE_CHECK(ao_ptr->form() == rn::AmbientOcclusionForm::Off);
    JAGE_CHECK(renderer.stats().ambient_occlusion == rn::AmbientOcclusionForm::Off);
    JAGE_CHECK(!renderer.stats().exposure_histogram && !renderer.stats().exposure_mean);
    bool saw_ao_warn = false;
    for (const std::string& w : cap.warnings) if (w.find("ao.form") != std::string::npos) saw_ao_warn = true;
    check_msg(saw_ao_warn, "forcing ao.form off must emit a warning");

    // Environment readback and non-flat CPU SH projection without RGBA32Float render targets.
    rn::EnvironmentReadback env_rb;
    check_msg(renderer.read_environment(env_rb), "read_environment must succeed without RGBA32Float targets");
    JAGE_CHECK(env_rb.atlas_scale == 1.0f);
    const auto sh_up = rn::evaluate_sh(env_rb.sh, 0.0f, 1.0f, 0.0f);
    const auto sh_dn = rn::evaluate_sh(env_rb.sh, 0.0f, -1.0f, 0.0f);
    JAGE_CHECK(sh_up[0] + sh_up[1] + sh_up[2] > 0.0f);
    check_msg(std::fabs((sh_up[2] - sh_dn[2])) > 1e-4f || std::fabs(sh_up[0] - sh_dn[0]) > 1e-4f, "CPU skybox SH must retain directional L1 variation");

    // Risk 16: float texture upload falls back to RGBA16Float when RGBA32Float linear filtering is denied; upload_bytes budgets RGBA16 as RGBA16Float.
    jage::assets::Image hdr_img;
    hdr_img.width = 4; hdr_img.height = 4; hdr_img.format = jage::assets::PixelFormat::RGBA32F; hdr_img.pixels.assign(4 * 4 * 16, 0);
    JAGE_CHECK(renderer.textures().staged_format(hdr_img) == r::Format::RGBA16Float);
    jage::assets::Image r16_img;
    r16_img.width = 4; r16_img.height = 4; r16_img.format = jage::assets::PixelFormat::RGBA16; r16_img.channels = 1; r16_img.pixels.assign(4 * 4 * 2, 0);
    JAGE_CHECK(rn::TextureStore::upload_bytes(std::span<const jage::assets::Image>(&r16_img, 1)) == 4u * 4u * 8u);

    std::size_t lit = 0;
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) {
        if (rgba[i] > 20 || rgba[i + 1] > 20 || rgba[i + 2] > 20) ++lit;
    }
    check_msg(lit > 1000, "LDR floor render produced too few lit pixels: " + std::to_string(lit));
    JAGE_CHECK(rn::count_magenta(rgba) == 0u);

    // in play off the frame the device's only post program, fxaa_ldr, arrives
    rn::RenderSettings play = rn::test_scene_settings();
    play.scene_hdr = qres.settings.scene_hdr;
    play.exposure_metering = qres.settings.exposure_metering;
    play.post = true;
    play.aa_method = rn::AaMethod::Fxaa;
    play.auto_exposure = true;
    const OffFramePost off = off_frame_post(*dev, play, 1, false);
    check_msg(off.arrived && off.post_passes == 1u, "no-float device in play: LDR FXAA pass never arrived off the frame, post passes " + std::to_string(off.post_passes));
    JAGE_CHECK(off.hdr_post_pipelines == 0u);
}

JAGE_TEST(floor, floor_shadow_atlas_three_forms_agree) {
    JobsGuard jobs;
    auto render_form = [](FloorMask mask, bool shadows, r::Format expected_fmt, std::vector<std::uint8_t>& rgba, std::vector<float>& atlas, std::uint32_t& atlas_side) -> bool {
        auto dev = make_masked(mask, "floor-shadow");
        if (!jage::test::require_graphics_device(dev, "floor_shadow_atlas_three_forms_agree")) return false;
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init: " + error);
        jage::ecs::World world;
        rn::TestScene scene;
        check_msg(rn::build_test_scene(renderer, world, scene, error), "build_test_scene: " + error);
        rn::RenderSettings s = rn::test_scene_settings();
        s.shadows = shadows;
        s.post = false;
        s.msaa = 1;
        check_msg(renderer.render_to_image(world, s, rgba, error), "render_to_image: " + error);
        JAGE_CHECK(dev->gpu_errors() == 0u);
        check_msg(dev->forbidden_rts().empty(), "forbidden render targets: " + join_strings(dev->forbidden_rts()));
        JAGE_CHECK(renderer.stats().shadow_atlas_format == expected_fmt);
        if (shadows) {
            JAGE_CHECK(renderer.read_shadow_atlas(atlas, atlas_side));
            world.get<jage::scene::Transform>(scene.camera)->position.x += 0.125f;
            world.advance_tick();
            std::vector<std::uint8_t> moved;
            JAGE_CHECK(renderer.render_to_image(world, s, moved, error));
            JAGE_CHECK(renderer.stats().sun_shadow_strips > 0 && dev->gpu_errors() == 0u);
        }
        return true;
    };

    std::vector<std::uint8_t> img_r32, img_r16, img_rgba8, img_noshadow;
    std::vector<float> atlas_r32, atlas_r16, atlas_rgba8;
    std::uint32_t side_r32 = 0, side_r16 = 0, side_rgba8 = 0;

    if (!render_form(FloorMask{}, true, r::Format::R32Float, img_r32, atlas_r32, side_r32)) return;
    FloorMask m16; m16.deny_r32f_rt = true;
    JAGE_CHECK(render_form(m16, true, r::Format::R16Float, img_r16, atlas_r16, side_r16));
    FloorMask m8; m8.deny_r32f_rt = true; m8.deny_r16f_rt = true;
    JAGE_CHECK(render_form(m8, true, r::Format::RGBA8Unorm, img_rgba8, atlas_rgba8, side_rgba8));
    JAGE_CHECK(render_form(FloorMask{}, false, r::Format::R32Float, img_noshadow, atlas_r32, side_r32));

    JAGE_CHECK(side_r32 == side_rgba8);
    std::size_t caster_texels = 0;
    double max_pack_err = 0.0;
    for (std::size_t i = 0; i < atlas_r32.size() && i < atlas_rgba8.size(); ++i) {
        if (atlas_r32[i] < 0.999f) ++caster_texels;
        max_pack_err = std::max(max_pack_err, std::fabs(static_cast<double>(atlas_r32[i]) - static_cast<double>(atlas_rgba8[i])));
    }
    check_msg(caster_texels > 100, "shadow atlas has no casters");
    check_msg(max_pack_err < 1e-4, "24-bit packed shadow atlas depth error too high: " + std::to_string(max_pack_err));

    JAGE_CHECK(img_r16.size() == img_r32.size() && img_rgba8.size() == img_r32.size() && img_noshadow.size() == img_r32.size());
    if (img_r16.size() != img_r32.size() || img_rgba8.size() != img_r32.size() || img_noshadow.size() != img_r32.size()) return;
    const double diff_r16 = mean_rgb_diff(img_r32, img_r16);
    const double diff_rgba8 = mean_rgb_diff(img_r32, img_rgba8);
    const double diff_noshadow = mean_rgb_diff(img_r32, img_noshadow);
    std::size_t shadowed_pixels = 0;
    double shadowed_diff_r16 = 0.0, shadowed_diff_rgba8 = 0.0;
    for (std::size_t i = 0; i + 3 < img_r32.size(); i += 4) {
        const int d = std::abs(int(img_r32[i]) - int(img_noshadow[i])) + std::abs(int(img_r32[i + 1]) - int(img_noshadow[i + 1])) + std::abs(int(img_r32[i + 2]) - int(img_noshadow[i + 2]));
        if (d > 24) {
            ++shadowed_pixels;
            shadowed_diff_r16 += (std::abs(int(img_r32[i]) - int(img_r16[i])) + std::abs(int(img_r32[i + 1]) - int(img_r16[i + 1])) + std::abs(int(img_r32[i + 2]) - int(img_r16[i + 2]))) / 3.0;
            shadowed_diff_rgba8 += (std::abs(int(img_r32[i]) - int(img_rgba8[i])) + std::abs(int(img_r32[i + 1]) - int(img_rgba8[i + 1])) + std::abs(int(img_r32[i + 2]) - int(img_rgba8[i + 2]))) / 3.0;
        }
    }
    check_msg(diff_noshadow > 0.5 && shadowed_pixels > 500, "test scene shadows did not visibly darken pixels (diff=" + std::to_string(diff_noshadow) + ", shadowed=" + std::to_string(shadowed_pixels) + ")");
    check_msg(diff_r16 < 1.5, "R16Float shadow image drifted from R32Float: " + std::to_string(diff_r16));
    check_msg(diff_rgba8 < 1.0, "RGBA8Unorm packed shadow image drifted from R32Float: " + std::to_string(diff_rgba8));
    check_msg(shadowed_diff_r16 / static_cast<double>(std::max<std::size_t>(shadowed_pixels, 1)) < 5.0, "R16Float shadowed pixels drifted");
    check_msg(shadowed_diff_rgba8 / static_cast<double>(std::max<std::size_t>(shadowed_pixels, 1)) < 2.0, "RGBA8Unorm shadowed pixels drifted");
}

JAGE_TEST(floor, floor_depth_pyramid_texture_and_ao) {
    JobsGuard jobs;
    auto make_depth = [](std::uint32_t w, std::uint32_t h) {
        std::vector<float> d(static_cast<std::size_t>(w) * h);
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x)
                d[static_cast<std::size_t>(y) * w + x] = 0.5f + 0.05f * static_cast<float>((x * 7u + y * 13u) % 97u) + (x == w - 1 && y == h - 1 ? -0.4f : 0.0f);
        return d;
    };

    {
        FloorMask m; m.mask_compute_buffers = true;
        auto dev = make_masked(m, "floor-pyr-r32");
        if (!jage::test::require_graphics_device(dev, "floor_depth_pyramid_texture_and_ao")) return;
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init: " + error);
        for (const auto [w, h] : std::vector<std::pair<std::uint32_t, std::uint32_t>>{{65, 37}, {64, 64}}) {
            const std::vector<float> src = make_depth(w, h);
            const std::vector<float> ref = rn::depth_pyramid_texture_cpu(src, w, h);
            std::vector<float> gpu;
            rn::DepthPyramidLayout layout;
            check_msg(renderer.read_depth_pyramid_texture(src, w, h, gpu, layout, error), "read_depth_pyramid_texture: " + error);
            JAGE_CHECK(gpu.size() == ref.size());
            if (gpu.size() != ref.size()) return;
            double max_rel = 0.0;
            for (std::size_t i = 0; i < ref.size(); ++i) {
                const double rel = std::fabs(static_cast<double>(gpu[i]) - static_cast<double>(ref[i])) / std::max(std::fabs(static_cast<double>(ref[i])), 1e-6);
                max_rel = std::max(max_rel, rel);
            }
            check_msg(max_rel < 1e-5, "R32Float texture depth pyramid relative error " + std::to_string(max_rel));
            if (w == 64 && h == 64) {
                const std::vector<float> buf_ref = rn::depth_pyramid_cpu(src, w, h);
                const rn::DepthPyramidLayout buf_lay = rn::depth_pyramid_layout(w, h);
                for (std::uint32_t l = 0; l < layout.levels; ++l) {
                    const rn::DepthPyramidLevel& lv = layout.level[l];
                    const rn::DepthPyramidLevel& blv = buf_lay.level[l];
                    for (std::uint32_t y = 0; y < lv.height; ++y)
                        for (std::uint32_t x = 0; x < lv.width; ++x) {
                            const float a = gpu[lv.offset_min + static_cast<std::size_t>(y) * lv.width + x];
                            const float b = buf_ref[blv.offset_min + rn::depth_pyramid_texel(blv, x, y)];
                            JAGE_CHECK(std::fabs(a - b) <= 1e-5f * std::max(std::fabs(b), 1.0f));
                        }
                }
            }
        }
        JAGE_CHECK(dev->compute_pipelines() == 0u);
    }

    {
        FloorMask m; m.mask_compute_buffers = true; m.deny_r32f_rt = true;
        auto dev = make_masked(m, "floor-pyr-r16");
        if (!jage::test::require_graphics_device(dev, "floor_depth_pyramid_texture_r16")) return;
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init: " + error);
        const std::vector<float> src = make_depth(64, 64);
        const std::vector<float> ref = rn::depth_pyramid_texture_cpu(src, 64, 64);
        std::vector<float> gpu;
        rn::DepthPyramidLayout layout;
        check_msg(renderer.read_depth_pyramid_texture(src, 64, 64, gpu, layout, error), "read_depth_pyramid_texture r16: " + error);
        JAGE_CHECK(renderer.stats().depth_pyramid_format == r::Format::R16Float);
        check_msg(dev->forbidden_rts().empty(), "forbidden render targets: " + join_strings(dev->forbidden_rts()));
        JAGE_CHECK(gpu.size() == ref.size());
        if (gpu.size() != ref.size()) return;
        double max_rel = 0.0;
        for (std::size_t i = 0; i < ref.size(); ++i) {
            const double rel = std::fabs(static_cast<double>(gpu[i]) - static_cast<double>(ref[i])) / std::max(std::fabs(static_cast<double>(ref[i])), 1e-6);
            max_rel = std::max(max_rel, rel);
        }
        check_msg(max_rel < 2e-3, "R16Float texture depth pyramid relative error " + std::to_string(max_rel));
    }

    auto render_ao = [](FloorMask mask, bool expect_tex, r::Format expect_fmt, std::vector<float>& out) -> bool {
        auto raw = jage::test::try_create_native_device("floor-ao", false);
        if (!jage::test::require_graphics_device(raw, "floor_ao")) return false;
        // a device whose compute writes no buffer has the texture pyramid alone, with and without the mask
        const bool inner_buffers = raw->capabilities().compute_buffers;
        auto dev = std::make_unique<MaskedDevice>(std::move(raw), mask);
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init: " + error);
        jage::ecs::World world;
        rn::AoScene scene;
        check_msg(rn::build_ao_scene(renderer, world, rn::AoSceneKind::Corner, scene, error), "build_ao_scene: " + error);
        rn::AmbientOcclusionSettings cfg;
        cfg.temporal = false;
        cfg.max_form = rn::AmbientOcclusionForm::Full;
        renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(cfg));
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 160; s.height = 90;
        s.msaa = 1;
        s.post = false;
        s.shadows = false;
        s.ambient_occlusion = rn::AmbientOcclusionForm::Full;
        s.debug_view = 9;
        check_msg(renderer.render_to_float(world, s, out, error), "render_to_float: " + error);
        JAGE_CHECK(dev->gpu_errors() == 0u);
        check_msg(dev->forbidden_rts().empty(), "forbidden render targets: " + join_strings(dev->forbidden_rts()));
        JAGE_CHECK(renderer.stats().depth_pyramid_texture == (expect_tex || !inner_buffers));
        JAGE_CHECK(renderer.stats().depth_pyramid_format == expect_fmt);
        JAGE_CHECK(renderer.stats().ambient_occlusion == rn::AmbientOcclusionForm::Full);
        return true;
    };

    std::vector<float> ao_buf, ao_tex32, ao_tex16;
    if (!render_ao(FloorMask{}, false, r::Format::R32Float, ao_buf)) return;
    FloorMask mt32; mt32.mask_compute_buffers = true;
    JAGE_CHECK(render_ao(mt32, true, r::Format::R32Float, ao_tex32));
    FloorMask mt16; mt16.mask_compute_buffers = true; mt16.deny_r32f_rt = true;
    JAGE_CHECK(render_ao(mt16, true, r::Format::R16Float, ao_tex16));

    auto mean_ao_diff = [](const std::vector<float>& a, const std::vector<float>& b) {
        double sum = 0;
        const std::size_t n = std::min(a.size(), b.size()) / 4;
        for (std::size_t i = 0; i < n; ++i) sum += std::fabs(static_cast<double>(a[i * 4]) - static_cast<double>(b[i * 4]));
        return sum / static_cast<double>(std::max<std::size_t>(n, 1));
    };
    JAGE_CHECK(!ao_buf.empty() && ao_tex32.size() == ao_buf.size() && ao_tex16.size() == ao_buf.size());
    const double d32 = mean_ao_diff(ao_buf, ao_tex32);
    const double d16 = mean_ao_diff(ao_buf, ao_tex16);
    check_msg(d32 < 0.02, "AO R32Float texture pyramid drifted from buffer pyramid: " + std::to_string(d32));
    check_msg(d16 < 0.03, "AO R16Float texture pyramid drifted from buffer pyramid: " + std::to_string(d16));
}

JAGE_TEST(floor, floor_mean_exposure_converges_without_compute) {
    JobsGuard jobs;
    FloorMask m;
    m.mask_compute = true;
    m.mask_compute_buffers = true;
    auto dev = make_masked(m, "floor-mean-exposure");
    if (!jage::test::require_graphics_device(dev, "floor_mean_exposure_converges_without_compute")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    check_msg(renderer.init(error), "renderer.init: " + error);
    JAGE_CHECK(dev->compute_pipelines() == 0u);

    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World world;
    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0, 6, 0};
    world.get<jage::scene::Transform>(cam)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->orthographic = true;
    c->ortho_size = 2.0f;
    c->near_plane = 0.1f;
    c->far_plane = 20.0f;
    c->msaa = 1;
    c->clear_flags = rn::CameraClearFlags::SolidColor;
    c->clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
    c->exposure_mode = rn::ExposureMode::Auto;
    c->ev100 = 10.0f;

    rn::VolumeProfile vp;
    {
        js::Value v;
        js::ParseError pe;
        const std::string text = R"({"format":"jage-volume-profile","effects":{"Exposure":{"minEv100":{"value":-6,"override":true},"maxEv100":{"value":24,"override":true},"adaptBrighter":{"value":0,"override":true},"adaptDarker":{"value":0,"override":true},"skyWeight":{"value":1,"override":true}}}})";
        JAGE_CHECK(js::parse(text, v, pe) && vp.from_json(v, error));
        renderer.volumes().bind_profile(901, vp);
        const auto vol = world.create<jage::scene::Transform, rn::Volume>();
        world.get<rn::Volume>(vol)->profile.id = 901;
    }

    const std::uint32_t quad_mesh = renderer.meshes().add_primitive("floor-quad", rn::make_plane(40.0f, 1));
    renderer.bind_mesh(902, quad_mesh);
    rn::GpuMaterial gm;
    gm.base_color[0] = gm.base_color[1] = gm.base_color[2] = 16.0f;
    gm.flags = rn::kUnlit;
    gm.sampler = renderer.textures().sampler();
    const std::uint32_t mat_bright = renderer.materials().add("floor-quad-bright", gm, "Unlit", false, false);
    gm.base_color[0] = gm.base_color[1] = gm.base_color[2] = 0.0625f;
    const std::uint32_t mat_dim = renderer.materials().add("floor-quad-dim", gm, "Unlit", false, false);
    renderer.bind_material(903, mat_bright);
    renderer.bind_material(904, mat_dim);

    const auto quad = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<rn::MeshRenderer>(quad)->mesh.id = 902;
    world.get<rn::MeshRenderer>(quad)->material.id = 903;
    world.advance_tick();

    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 64; s.height = 64;
    s.msaa = 1;
    s.shadows = false;
    s.auto_exposure = true;
    s.exposure_metering = rn::ExposureMeteringMode::Mean;
    s.scene_hdr = true;

    std::vector<std::uint8_t> rgba;
    for (int f = 0; f < 6; ++f) {
        s.time_seconds = static_cast<double>(f) * 0.1;
        check_msg(renderer.render_to_image(world, s, rgba, error), "render bright: " + error);
        JAGE_CHECK(renderer.stats().exposure_mean);
        JAGE_CHECK(!renderer.stats().exposure_histogram);
    }
    const float bright_ev = renderer.stats().exposure_ev100;

    world.get<rn::MeshRenderer>(quad)->material.id = 904;
    world.advance_tick();
    for (int f = 6; f < 14; ++f) {
        s.time_seconds = static_cast<double>(f) * 0.1;
        check_msg(renderer.render_to_image(world, s, rgba, error), "render dim: " + error);
    }
    const float dim_ev = renderer.stats().exposure_ev100;
    const float delta = bright_ev - dim_ev;
    check_msg(delta > 6.5f && delta < 9.5f, "mean exposure 256x luminance ratio expected ~8 EV delta, got " + std::to_string(delta) + " (bright=" + std::to_string(bright_ev) + ", dim=" + std::to_string(dim_ev) + ")");
    JAGE_CHECK(dev->compute_pipelines() == 0u);

    s.scene_hdr = false;
    check_msg(renderer.render_to_image(world, s, rgba, error), "render ldr: " + error);
    JAGE_CHECK(!renderer.stats().exposure_auto && !renderer.stats().exposure_mean && !renderer.stats().exposure_histogram);

    // in play off the frame, with float targets and no compute: lut, uber and FXAA and the mean exposure arrive
    rn::RenderSettings play = rn::test_scene_settings();
    play.scene_hdr = true;
    play.post = true;
    play.aa_method = rn::AaMethod::Fxaa;
    play.auto_exposure = true;
    play.exposure_metering = rn::ExposureMeteringMode::Mean;
    const OffFramePost off = off_frame_post(*dev, play, 2, true);
    check_msg(off.arrived, "no-compute device in play: post passes " + std::to_string(off.post_passes) + ", mean exposure " + std::to_string(off.exposure_mean));
    JAGE_CHECK(dev->compute_pipelines() == 0u);
}

JAGE_TEST(floor, floor_ldr_forward_form_and_quality_gating) {
    JobsGuard jobs;
    auto dev = jage::test::try_create_native_device("floor-ldr", false);
    if (!jage::test::require_graphics_device(dev, "floor_ldr_forward_form_and_quality_gating")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    check_msg(renderer.init(error), "renderer.init: " + error);
    jage::ecs::World world;
    rn::TestScene scene;
    check_msg(rn::build_test_scene(renderer, world, scene, error), "build_test_scene: " + error);

    rn::RenderSettings s = rn::test_scene_settings();
    s.msaa = 1;
    s.auto_exposure = false;

    std::vector<std::uint8_t> hdr_none, ldr_none, hdr_neutral, ldr_neutral;
    s.scene_hdr = true; s.post = false; s.display_transform = rn::TonemappingMode::None;
    check_msg(renderer.render_to_image(world, s, hdr_none, error), "hdr_none: " + error);
    s.scene_hdr = false; s.post = false; s.display_transform = rn::TonemappingMode::None;
    check_msg(renderer.render_to_image(world, s, ldr_none, error), "ldr_none: " + error);
    JAGE_CHECK(!renderer.stats().scene_hdr);

    s.scene_hdr = true; s.post = true; s.display_transform = rn::TonemappingMode::Neutral;
    world.get<rn::Camera>(scene.camera)->post_processing = true;
    world.advance_tick();
    check_msg(renderer.render_to_image(world, s, hdr_neutral, error), "hdr_neutral: " + error);
    s.scene_hdr = false; s.post = false; s.display_transform = rn::TonemappingMode::Neutral;
    check_msg(renderer.render_to_image(world, s, ldr_neutral, error), "ldr_neutral: " + error);

    const double diff_none = mean_rgb_diff(hdr_none, ldr_none);
    const double diff_neutral = mean_rgb_diff(hdr_neutral, ldr_neutral);
    check_msg(diff_none < 3.0, "LDR forward (none) drifted from HDR (post off): " + std::to_string(diff_none));
    check_msg(diff_neutral < 4.0, "LDR forward (neutral) drifted from HDR + Neutral: " + std::to_string(diff_neutral));

    for (const rn::TonemappingMode mode : {rn::TonemappingMode::ACES, rn::TonemappingMode::Filmic, rn::TonemappingMode::AgX}) {
        std::vector<std::uint8_t> hdr_m, ldr_m;
        s.scene_hdr = true; s.post = true; s.aa_method = rn::AaMethod::None; s.display_transform = mode;
        check_msg(renderer.render_to_image(world, s, hdr_m, error), "hdr tonemap: " + error);
        s.scene_hdr = false; s.post = false; s.aa_method = rn::AaMethod::None; s.display_transform = mode;
        check_msg(renderer.render_to_image(world, s, ldr_m, error), "ldr tonemap: " + error);
        const double dm = mean_rgb_diff(hdr_m, ldr_m);
        check_msg(dm < 4.5, "LDR forward tonemap mode " + std::to_string(static_cast<int>(mode)) + " drifted from HDR: " + std::to_string(dm));
    }

    // FXAA in LDR mode must bind gParams and match HDR FXAA with zero GPU errors.
    std::vector<std::uint8_t> hdr_fxaa, ldr_fxaa;
    s.scene_hdr = true; s.post = true; s.aa_method = rn::AaMethod::Fxaa; s.display_transform = rn::TonemappingMode::Neutral;
    check_msg(renderer.render_to_image(world, s, hdr_fxaa, error), "hdr fxaa: " + error);
    s.scene_hdr = false; s.post = true; s.aa_method = rn::AaMethod::Fxaa; s.display_transform = rn::TonemappingMode::Neutral;
    check_msg(renderer.render_to_image(world, s, ldr_fxaa, error), "ldr fxaa: " + error);
    JAGE_CHECK(dev->gpu_errors() == 0u);
    JAGE_CHECK(renderer.stats().post_passes == 1u);
    const double fxaa_hdr_diff = mean_rgb_diff(hdr_fxaa, ldr_fxaa);
    const double fxaa_self_diff = mean_rgb_diff(ldr_neutral, ldr_fxaa);
    check_msg(fxaa_hdr_diff < 4.5, "LDR FXAA drifted from HDR FXAA: " + std::to_string(fxaa_hdr_diff) + " (vs ldr_neutral=" + std::to_string(fxaa_self_diff) + ")");

    rn::RenderSettings round;
    round.scene_hdr = false;
    round.exposure_metering = rn::ExposureMeteringMode::Mean;
    const js::Value encoded = rn::render_settings_to_json(round);
    rn::RenderSettings decoded;
    std::vector<std::string> issues;
    rn::render_settings_from_json(encoded, decoded, issues);
    check_msg(issues.empty(), "render_settings_from_json issues: " + join_strings(issues));
    JAGE_CHECK(!decoded.scene_hdr);
    JAGE_CHECK(decoded.exposure_metering == rn::ExposureMeteringMode::Mean);

    r::Capabilities caps;
    caps.compute = true; caps.compute_buffers = false; caps.indirect_draws = false; caps.hdr_targets = false; caps.storage_textures = true;
    rn::QualityRequest req;
    req.tier = "high";
    req.capabilities = &caps;
    const rn::QualityResolution res = rn::resolve_quality(req);
    JAGE_CHECK(!res.settings.scene_hdr);
    JAGE_CHECK(res.settings.contact_shadows == rn::ContactShadowsTier::Off);
    JAGE_CHECK(res.settings.exposure_metering == rn::ExposureMeteringMode::Mean);
    JAGE_CHECK(res.settings.cull_stage == rn::CullStage::Cpu);
    JAGE_CHECK(res.settings.occlusion == rn::Occlusion::Off);
    JAGE_CHECK(!res.settings.indirect);
    JAGE_CHECK(res.settings.sky_gpu_tables);
    JAGE_CHECK(res.settings.scene_clipmap != rn::SceneClipmapTier::Off);

    caps.storage_textures = false;
    const rn::QualityResolution res2 = rn::resolve_quality(req);
    JAGE_CHECK(!res2.settings.sky_gpu_tables);
    JAGE_CHECK(res2.settings.scene_clipmap == rn::SceneClipmapTier::Off);

    // the LDR forward form on a device with float targets: in play off the frame the LDR FXAA pass arrives and no HDR post program is made
    auto play_dev = make_masked(FloorMask{}, "floor-ldr-play");
    JAGE_CHECK(play_dev != nullptr);
    if (play_dev == nullptr) return;
    rn::RenderSettings play = rn::test_scene_settings();
    play.scene_hdr = false;
    play.post = true;
    play.aa_method = rn::AaMethod::Fxaa;
    play.auto_exposure = true;
    const OffFramePost off = off_frame_post(*play_dev, play, 1, false);
    check_msg(off.arrived && off.post_passes == 1u, "LDR forward form in play: LDR FXAA pass never arrived off the frame, post passes " + std::to_string(off.post_passes));
    check_msg(off.hdr_post_pipelines == 0u, "LDR forward form in play made HDR post programs its frame never binds: " + std::to_string(off.hdr_post_pipelines));
}

namespace {
struct DiagWarningCapture {
    std::vector<std::string> messages;
    DiagWarningCapture() { jage::core::set_diagnostic_listener(&on_diag, this, nullptr); }
    ~DiagWarningCapture() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    DiagWarningCapture(const DiagWarningCapture&) = delete;
    DiagWarningCapture& operator=(const DiagWarningCapture&) = delete;
    static void on_diag(const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Warning) static_cast<DiagWarningCapture*>(user)->messages.emplace_back(d.message);
    }
    [[nodiscard]] std::size_t count(std::string_view a, std::string_view b) const {
        std::size_t n = 0;
        for (const std::string& m : messages) if (m.find(a) != std::string::npos && m.find(b) != std::string::npos) ++n;
        return n;
    }
    [[nodiscard]] bool has(std::string_view a, std::string_view b) const { return count(a, b) > 0; }
};

float half_bits_to_float(std::uint16_t h) noexcept {
    const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 31u, man = h & 1023u;
    const float v = exp == 0 ? std::ldexp(static_cast<float>(man), -24) : exp == 31 ? (man != 0 ? std::nanf("") : HUGE_VALF) : std::ldexp(static_cast<float>(man | 1024u), static_cast<int>(exp) - 25);
    return sign != 0 ? -v : v;
}

FloorMask es31_min_mask() noexcept {
    FloorMask m;
    m.mask_compute_buffers = true;
    m.mask_indirect_draws = true;
    m.max_compute_storage_blocks = r::kEs31MinComputeStorageBlocks;
    m.max_compute_image_uniforms = r::kEs31MinComputeImageUniforms;
    m.max_compute_invocations = r::kEs31MinComputeInvocations;
    m.max_compute_shared_bytes = r::kEs31MinComputeSharedBytes;
    return m;
}

// The gl31 cases mask a device down to the ES 3.1 minimums, so the device under the mask has to run compute on storage textures.
bool runs_gl31_compute(const r::Device& dev, const char* what) {
    const r::Capabilities& c = dev.capabilities();
    if (c.compute && c.storage_textures) return true;
    std::printf("    the device has no %s: %s is not checked\n", c.compute ? "storage_textures" : "compute", what);
    return false;
}

r::BindingKind to_rhi_binding_kind(jage::shaders::BindingKind k) noexcept {
    switch (k) {
        case jage::shaders::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case jage::shaders::BindingKind::Texture: return r::BindingKind::Texture;
        case jage::shaders::BindingKind::Sampler: return r::BindingKind::Sampler;
        case jage::shaders::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case jage::shaders::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        default: return r::BindingKind::StorageBuffer;
    }
}
}  // namespace

JAGE_TEST(floor, the_slots_material_reader_loads_every_texel_of_the_record) {
    std::string text;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(jage::shaders::engine_library_path(), "renderer/common.slang"), text));
    const std::string_view reader = "record_at<Material, ";
    const std::size_t at = text.find(reader);
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    const int texels = std::atoi(text.c_str() + at + reader.size());
    JAGE_CHECK(static_cast<std::size_t>(texels) * 16u == sizeof(rn::GpuMaterial));
}

JAGE_TEST(floor, floor_gl31_compute_needs_fit_es31_minimums_and_glsl_es_310) {
    struct EntrySpec { const char* family; const char* rel; const char* entry; };
    constexpr EntrySpec kEntries[] = {
        {"sky_tables", "weather/sky_tables.slang", "csSkyView"},
        {"scene_clipmap", "renderer/scene_clipmap_scatter.slang", "csScatter"},
        {"scene_clipmap", "renderer/scene_clipmap_distance.slang", "csDistance"},
        {"scene_clipmap", "renderer/scene_clipmap_reach.slang", "csReach"},
        {"scene_clipmap", "renderer/scene_clipmap_trace.slang", "csTrace"},
        {"scene_clipmap", "renderer/scene_clipmap_filter.slang", "csFilter"},
        {"scene_clipmap", "renderer/scene_clipmap_direct.slang", "csDirect"},
        {"scene_clipmap", "renderer/scene_clipmap_keep.slang", "csKeep"},
        {"scene_clipmap", "renderer/scene_clipmap_bounce_filter.slang", "csBounceFilter"},
        {"scene_clipmap", "renderer/scene_clipmap_fade_keep.slang", "csFadeKeep"},
        {"water/ocean", "water/ocean.slang", "csEvolve"},
        {"water/ocean", "water/ocean.slang", "csFftLines"},
        {"water/ocean", "water/ocean.slang", "csUnpack"},
        {"water/ocean", "water/ocean.slang", "csDownsample"},
        {"water/wake_mips", "water/wake_mips.slang", "csWakeMips"},
        {"terrain_cdlod", "renderer/terrain_cdlod.slang", "csTerrainNormals"},
    };
    r::Capabilities es31_min;
    es31_min.compute = true;
    es31_min.storage_textures = true;
    es31_min.max_compute_storage_blocks = r::kEs31MinComputeStorageBlocks;
    es31_min.max_compute_image_uniforms = r::kEs31MinComputeImageUniforms;
    es31_min.max_compute_invocations = r::kEs31MinComputeInvocations;
    es31_min.max_compute_shared_bytes = r::kEs31MinComputeSharedBytes;

    std::unique_ptr<r::Device> gl31_dev = jage::test::create_gles_device(r::DeviceClass::Gl31, "GLSL ES 3.10 compute pipelines");
    if (gl31_dev != nullptr) {
        JAGE_CHECK(gl31_dev->capabilities().compute);
        JAGE_CHECK(gl31_dev->capabilities().max_compute_storage_blocks >= r::kEs31MinComputeStorageBlocks);
        JAGE_CHECK(gl31_dev->capabilities().max_compute_image_uniforms >= r::kEs31MinComputeImageUniforms);
        std::unique_ptr<r::Device> gl30_dev = jage::test::create_gles_device(r::DeviceClass::Gl30, "GL ES 3.0 compute limit zeroing");
        if (gl30_dev != nullptr) {
            JAGE_CHECK(!gl30_dev->capabilities().compute);
            JAGE_CHECK(gl30_dev->capabilities().max_compute_storage_blocks == 0u);
            JAGE_CHECK(gl30_dev->capabilities().max_compute_image_uniforms == 0u);
        }
    }

    const std::string lib = jage::shaders::engine_library_path();
    for (const EntrySpec& spec : kEntries) {
        jage::shaders::CompileRequest req;
        req.source_path = jage::platform::join(lib, spec.rel);
        req.search_paths = {jage::platform::join(lib, "rhi"), jage::platform::join(lib, "renderer")};
        req.entry = spec.entry;
        req.stage = jage::shaders::Stage::Compute;
        req.target = jage::shaders::Target::GlslEs;
        req.site = "test_floor.cpp";
        const jage::shaders::CompileResult res = jage::shaders::compile(req);
        check_msg(res.ok, std::string("GLSL ES 3.10 compile failed for ") + spec.rel + " " + spec.entry + ": " + res.diagnostics);
        const std::string text(reinterpret_cast<const char*>(res.code.data()), res.code.size());
        check_msg(text.starts_with("#version 310 es"), std::string(spec.entry) + " missing #version 310 es header");
        check_msg(text.find("layout(local_size_x") != std::string::npos, std::string(spec.entry) + " missing local_size layout");
        check_msg(text.find("#error") == std::string::npos, std::string(spec.entry) + " emitted #error in GLSL ES 3.10: " + text.substr(0, 300));
        check_msg(text.find("GL_EXT_nonuniform_qualifier") == std::string::npos, std::string(spec.entry) + " emitted Vulkan nonuniform qualifier");

        // Verify mandatory ESSL 3.10 image format layout qualifiers and 0-based reflected binding parity.
        std::uint32_t next_ubo = 0, next_ssbo = 0, next_img = 0, next_tex = 0;
        std::vector<r::ShaderBinding> rhi_bindings;
        for (const jage::shaders::Binding& b : res.bindings) {
            JAGE_CHECK(b.set == 0u);
            check_msg(!b.name.empty() && b.name[0] != '_', std::string(spec.entry) + " has synthetic binding name: " + b.name);
            check_msg(text.find(b.name) != std::string::npos, std::string(spec.entry) + " reflected binding missing from GLSL text: " + b.name);
            rhi_bindings.push_back(r::ShaderBinding{b.name, to_rhi_binding_kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
            if (b.kind == jage::shaders::BindingKind::ConstantBuffer || b.kind == jage::shaders::BindingKind::PushConstant) {
                JAGE_CHECK(b.slot == next_ubo);
                next_ubo += b.count;
            } else if (b.kind == jage::shaders::BindingKind::StorageBuffer) {
                JAGE_CHECK(b.slot == next_ssbo && b.slot < r::kEs31MinComputeStorageBlocks);
                next_ssbo += b.count;
            } else if (b.kind == jage::shaders::BindingKind::StorageTexture) {
                JAGE_CHECK(b.slot == next_img && b.slot < r::kEs31MinComputeImageUniforms);
                next_img += b.count;
                const std::string decl_pat = "layout(binding = " + std::to_string(b.slot) + ", ";
                check_msg(text.find(decl_pat) != std::string::npos, std::string(spec.entry) + " storage image " + b.name + " missing ESSL 3.10 format layout qualifier");
            } else if (b.kind == jage::shaders::BindingKind::Texture) {
                JAGE_CHECK(b.slot == next_tex);
                next_tex += b.count;
            }
        }
        JAGE_CHECK(next_ssbo == res.compute_storage_buffers);
        JAGE_CHECK(next_img == res.compute_storage_images);

        std::uint32_t tg[3] = {1, 1, 1};
        if (res.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) tg[i] = res.threadgroup[static_cast<std::size_t>(i)];
        const r::ComputeEntryNeeds needs = r::compute_entry_needs(spec.entry, res.compute_storage_buffers, res.compute_storage_images, tg, res.shared_memory_bytes);
        const std::string excess = r::compute_entry_limit_excess(es31_min, needs);
        check_msg(excess.empty(), std::string(spec.family) + " " + spec.entry + " exceeds ES 3.1 minimum: " + excess);
        JAGE_CHECK(needs.invocations > 0u && needs.invocations <= r::kEs31MinComputeInvocations);
        JAGE_CHECK(needs.storage_blocks <= r::kEs31MinComputeStorageBlocks);
        JAGE_CHECK(needs.image_uniforms <= r::kEs31MinComputeImageUniforms);
        JAGE_CHECK(needs.shared_bytes <= r::kEs31MinComputeSharedBytes);

        if (gl31_dev != nullptr) {
            r::ShaderDesc sd;
            sd.stage = r::ShaderStage::Compute;
            sd.code = res.code;
            sd.entry = jage::shaders::entry_function_name(spec.entry);
            sd.bindings = rhi_bindings;
            for (int i = 0; i < 3; ++i) sd.threadgroup[i] = tg[i];
            sd.code_hash = res.key;
            sd.name = spec.entry;
            auto sh = gl31_dev->create_shader(sd);
            check_msg(sh != nullptr, std::string("gl31 create_shader failed for ") + spec.entry);
            if (sh != nullptr) {
                r::ComputePipelineDesc cd;
                cd.compute = sh.get();
                cd.name = spec.entry;
                const r::PipelineHandle pipe = gl31_dev->create_compute_pipeline(cd);
                check_msg(pipe.valid(), std::string("gl31 create_compute_pipeline failed for ") + spec.entry);
                if (pipe.valid()) gl31_dev->destroy(pipe);
            }
            JAGE_CHECK(gl31_dev->gpu_errors() == 0u);
        }
    }

    // Native SPIR-V stats must exclude Set 1 bindless handle tables (csTerrainNormals has 2 SSBOs, not 3).
    {
        jage::shaders::CompileRequest req;
        req.source_path = jage::platform::join(lib, "renderer/terrain_cdlod.slang");
        req.search_paths = {jage::platform::join(lib, "rhi"), jage::platform::join(lib, "renderer")};
        req.entry = "csTerrainNormals";
        req.stage = jage::shaders::Stage::Compute;
        req.target = jage::shaders::Target::Spirv;
        req.site = "test_floor.cpp";
        const jage::shaders::CompileResult res = jage::shaders::compile(req);
        check_msg(res.ok, "SPIR-V compile failed for csTerrainNormals: " + res.diagnostics);
        JAGE_CHECK(res.compute_storage_buffers == 2u);
        JAGE_CHECK(res.compute_storage_images == 0u);
    }
}

JAGE_TEST(floor, floor_gl31_limit_check_falls_back_with_warning) {
    JobsGuard jobs;
    auto probe = jage::test::try_create_native_device("floor-gl31-limit-probe", false);
    if (!jage::test::require_graphics_device(probe, "floor_gl31_limit_check_falls_back_with_warning")) return;
    if (!runs_gl31_compute(*probe, "floor_gl31_limit_check_falls_back_with_warning")) return;
    probe.reset();

    // 1) sky_tables needs 2 image uniforms -> cap to 1
    {
        DiagWarningCapture warn;
        FloorMask mask = es31_min_mask();
        mask.max_compute_image_uniforms = 1;
        auto dev = std::make_unique<MaskedDevice>(jage::test::try_create_native_device("floor-limit-sky", false), mask);
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init sky: " + error);
        dev->reset_counters();
        rn::GpuSkyTables gpu_sky(renderer, "limit-sky", false);
        JAGE_CHECK(!gpu_sky.available());
        JAGE_CHECK(dev->compute_pipelines() == 0u);
        check_msg(warn.has("sky_tables", "image uniforms"), "sky_tables limit warning missing");
    }
    // a class without compute or storage textures takes the CPU table without a word: sky.gpu_tables names both
    for (const bool no_compute : {true, false}) {
        DiagWarningCapture warn;
        FloorMask mask = es31_min_mask();
        mask.mask_compute = no_compute;
        mask.mask_storage_textures = true;
        auto dev = std::make_unique<MaskedDevice>(jage::test::try_create_native_device("floor-class-sky", false), mask);
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init class sky: " + error);
        dev->reset_counters();
        rn::GpuSkyTables gpu_sky(renderer, "class-sky", false);
        JAGE_CHECK(!gpu_sky.available());
        JAGE_CHECK(dev->compute_pipelines() == 0u);
        check_msg(!warn.has("sky_tables", ""), "a device class without the sky table's capabilities warned: " + join_strings(warn.messages));
    }
    // 2) scene_clipmap csScatter and csTrace need 2 image uniforms -> cap to 1
    {
        DiagWarningCapture warn;
        FloorMask mask = es31_min_mask();
        mask.max_compute_image_uniforms = 1;
        auto dev = std::make_unique<MaskedDevice>(jage::test::try_create_native_device("floor-limit-clipmap", false), mask);
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init clipmap: " + error);
        jage::ecs::World world;
        rn::TestScene scene;
        check_msg(rn::build_test_scene(renderer, world, scene, error), "build_test_scene: " + error);
        dev->reset_counters();
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 64; s.height = 64; s.msaa = 1; s.auto_exposure = false; s.sky_gpu_tables = false; s.dynamic_gi = true; s.scene_clipmap = rn::SceneClipmapTier::Low;
        std::vector<std::uint8_t> rgba;
        check_msg(renderer.render_to_image(world, s, rgba, error), "render clipmap fallback 1: " + error);
        check_msg(renderer.render_to_image(world, s, rgba, error), "render clipmap fallback 2: " + error);
        JAGE_CHECK(renderer.stats().scene_clipmap == rn::SceneClipmapTier::Off);
        JAGE_CHECK(dev->compute_pipelines() == 0u);
        JAGE_CHECK(dev->gpu_errors() == 0u);
        check_msg(rn::refusal_test::skips(*dev, "gi.scene_clipmap") || warn.count("scene_clipmap", "image uniforms") == 1u, "scene_clipmap limit warning must emit once across frames");
    }
    // 2b) max_compute_invocations = 64 rejects csDistance (128 invocations) across 2 frames with one Warning
    {
        DiagWarningCapture warn;
        FloorMask mask = es31_min_mask();
        mask.max_compute_invocations = 64;
        auto dev = std::make_unique<MaskedDevice>(jage::test::try_create_native_device("floor-limit-invocations", false), mask);
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init inv: " + error);
        jage::ecs::World world;
        rn::TestScene scene;
        check_msg(rn::build_test_scene(renderer, world, scene, error), "build_test_scene inv: " + error);
        dev->reset_counters();
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 64; s.height = 64; s.msaa = 1; s.auto_exposure = false; s.sky_gpu_tables = false; s.dynamic_gi = true; s.scene_clipmap = rn::SceneClipmapTier::Low;
        std::vector<std::uint8_t> rgba;
        check_msg(renderer.render_to_image(world, s, rgba, error), "render inv fallback 1: " + error);
        check_msg(renderer.render_to_image(world, s, rgba, error), "render inv fallback 2: " + error);
        JAGE_CHECK(renderer.stats().scene_clipmap == rn::SceneClipmapTier::Off);
        JAGE_CHECK(dev->compute_pipelines() == 0u);
        JAGE_CHECK(dev->gpu_errors() == 0u);
        check_msg(rn::refusal_test::skips(*dev, "gi.scene_clipmap") || warn.count("scene_clipmap", "workgroup invocations") == 1u, "scene_clipmap invocations limit warning must emit once");
    }
    // 3) water/wake_mips csWakeMips needs 4 image uniforms -> cap to 3; water/ocean csFftLines needs 4096 shared bytes -> cap to 2048
    {
        DiagWarningCapture warn;
        FloorMask mask = es31_min_mask();
        mask.max_compute_image_uniforms = 3;
        mask.max_compute_shared_bytes = 2048;
        auto dev = std::make_unique<MaskedDevice>(jage::test::try_create_native_device("floor-limit-water", false), mask);
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init water: " + error);
        jage::water::attach_renderer(renderer);
        jage::ecs::World world;
        const auto cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0.0f, 12.0f, 30.0f};
        world.get<rn::Camera>(cam)->far_plane = 500.0f;
        const auto oc = world.create<jage::scene::Transform, jage::water::Ocean>();
        world.get<jage::water::Ocean>(oc)->preset = jage::water::OceanPreset::Swell;
        world.get<jage::water::Ocean>(oc)->tier = jage::water::OceanTier::Medium;
        jage::water::submit_wake(world, jage::water::steady_wake(0.0, 0.0, 0.0f, 8.0f, 0.0f, 12.0f, 5.0, 12.0f, 3.5f, 0.5f, 0.6f));
        world.advance_tick();
        dev->reset_counters();
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 64; s.height = 64; s.msaa = 1; s.shadows = false; s.auto_exposure = false; s.sky_gpu_tables = false; s.scene_clipmap = rn::SceneClipmapTier::Off;
        s.time_seconds = 5.0;
        std::vector<std::uint8_t> rgba;
        check_msg(renderer.render_to_image(world, s, rgba, error), "render water limit fallback: " + error);
        JAGE_CHECK(dev->compute_pipelines() == 0u);
        JAGE_CHECK(dev->gpu_errors() == 0u);
        check_msg(warn.has("water/ocean", "shared bytes"), "water/ocean shared bytes limit warning missing");
        check_msg(warn.has("water/wake_mips", "image uniforms"), "water/wake_mips image uniforms limit warning missing");
        jage::water::detach_renderer(renderer);
    }
    // 4) terrain_cdlod csTerrainNormals needs 2 storage blocks -> cap to 1 (falls back to fragment terrain normals)
    {
        DiagWarningCapture warn;
        FloorMask mask = es31_min_mask();
        mask.max_compute_storage_blocks = 1;
        auto dev = std::make_unique<MaskedDevice>(jage::test::try_create_native_device("floor-limit-terrain", false), mask);
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init terrain: " + error);
        jage::scene::WorldTerrain wt;
        wt.set = true; wt.samples = 17; wt.base = 0.0; wt.quantum = 0.01;
        jage::scene::WorldGrid wg;
        wg.cell = 16.0; wg.count_x = 1; wg.count_z = 1;
        jage::terrain::TerrainMaterial mat;
        auto tr = jage::terrain::TerrainRenderer::create(renderer, wt, wg, 1, mat, error);
        check_msg(tr != nullptr, "TerrainRenderer::create: " + error);
        if (!tr) return;
        std::vector<float> heights(wt.samples * wt.samples, 0.0f);
        for (std::uint32_t z = 0; z < wt.samples; ++z)
            for (std::uint32_t x = 0; x < wt.samples; ++x) heights[z * wt.samples + x] = 0.25f * static_cast<float>(x) + 0.15f * static_cast<float>(z);
        jage::terrain::RenderTile tile;
        check_msg(jage::terrain::bake_tile(wt, 0, 0, heights, {}, tile, error), "bake_tile: " + error);
        check_msg(tr->add(std::move(tile), error), "tr->add: " + error);
        dev->reset_counters();
        const std::uint32_t pts[] = {4, 4, 0, 8, 8, 0};
        std::vector<float> out;
        check_msg(tr->read_sample_normals(pts, out, error), "read_sample_normals fallback: " + error);
        JAGE_CHECK(out.size() == 6u);
        JAGE_CHECK(dev->compute_pipelines() == 0u);
        check_msg(warn.count("terrain_cdlod", "storage blocks") == 1u, "terrain_cdlod storage blocks limit warning missing");
    }
    // 4b) terrain_cdlod csTerrainNormals succeeds at exact limit max_compute_storage_blocks = 2
    {
        FloorMask mask = es31_min_mask();
        mask.max_compute_storage_blocks = 2;
        auto dev = std::make_unique<MaskedDevice>(jage::test::try_create_native_device("floor-exact-terrain", false), mask);
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init exact terrain: " + error);
        jage::scene::WorldTerrain wt;
        wt.set = true; wt.samples = 17; wt.base = 0.0; wt.quantum = 0.01;
        jage::scene::WorldGrid wg;
        wg.cell = 16.0; wg.count_x = 1; wg.count_z = 1;
        jage::terrain::TerrainMaterial mat;
        auto tr = jage::terrain::TerrainRenderer::create(renderer, wt, wg, 1, mat, error);
        check_msg(tr != nullptr, "TerrainRenderer::create exact: " + error);
        if (!tr) return;
        std::vector<float> heights(wt.samples * wt.samples, 0.0f);
        jage::terrain::RenderTile tile;
        check_msg(jage::terrain::bake_tile(wt, 0, 0, heights, {}, tile, error), "bake_tile exact: " + error);
        check_msg(tr->add(std::move(tile), error), "tr->add exact: " + error);
        dev->reset_counters();
        const std::uint32_t pts[] = {4, 4, 0};
        std::vector<float> out;
        check_msg(tr->read_sample_normals(pts, out, error), "read_sample_normals exact: " + error);
        JAGE_CHECK(dev->compute_pipelines() == 1u);
    }
}

JAGE_TEST(floor, floor_gl31_compute_matches_gl30_fallback) {
    JobsGuard jobs;
    auto probe = jage::test::try_create_native_device("floor-gl31-cmp-probe", false);
    if (!jage::test::require_graphics_device(probe, "floor_gl31_compute_matches_gl30_fallback")) return;
    if (!runs_gl31_compute(*probe, "floor_gl31_compute_matches_gl30_fallback")) return;
    probe.reset();

    const FloorMask gl31_mask = es31_min_mask();
    FloorMask gl30_mask = es31_min_mask();
    gl30_mask.mask_compute = true;
    gl30_mask.mask_storage_textures = true;

    // 1) sky_tables: gl31 compute under ES 3.1 min limits matches CPU build_sky_view within 0.06%
    {
        auto dev = std::make_unique<MaskedDevice>(jage::test::try_create_native_device("floor-gl31-sky", false), gl31_mask);
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), "renderer.init sky: " + error);
        rn::GpuSkyTables gpu_sky(renderer, "floor-sky", false);
        check_msg(gpu_sky.available(), "GpuSkyTables must be available under ES 3.1 minimum limits");
        const auto tables = jage::weather::cached_tables(jage::weather::Atmosphere{});
        const jage::weather::Vec3 sun{0.0f, 0.5f, -0.8660254f}, moon{0.0f, -0.5f, 0.8660254f};
        rn::GpuSkyTables::Request req;
        req.tables = tables;
        req.frame = jage::weather::sky_view_frame(*tables, 2.0f, sun, moon, 0.0f);
        req.first_illuminance = 80000.0f;
        req.scale = 1.0f / 10000.0f;
        check_msg(gpu_sky.build(req), "GpuSkyTables::build failed");
        std::vector<float> gpu_rgb;
        check_msg(gpu_sky.read(gpu_rgb, false), "GpuSkyTables::read failed");
        const jage::weather::SkyView cpu_sky = jage::weather::build_sky_view(*tables, 2.0f, sun, req.first_illuminance, moon, 0.0f);
        JAGE_CHECK(gpu_rgb.size() == cpu_sky.luminance.size() * 3);
        double max_rel = 0.0;
        for (std::size_t i = 0; i * 3 + 2 < gpu_rgb.size() && i < cpu_sky.luminance.size(); ++i) {
            const double c[3] = {static_cast<double>(cpu_sky.luminance[i].x) * static_cast<double>(req.scale),
                                 static_cast<double>(cpu_sky.luminance[i].y) * static_cast<double>(req.scale),
                                 static_cast<double>(cpu_sky.luminance[i].z) * static_cast<double>(req.scale)};
            for (int k = 0; k < 3; ++k) {
                const double denom = std::max(1e-3, std::fabs(c[k]));
                max_rel = std::max(max_rel, std::fabs(static_cast<double>(gpu_rgb[i * 3 + static_cast<std::size_t>(k)]) - c[k]) / denom);
            }
        }
        check_msg(max_rel < 0.0006, "sky_tables GPU vs CPU relative diff exceeded 0.06%: " + std::to_string(max_rel));
        JAGE_CHECK(dev->gpu_errors() == 0u);
    }

    // 2) scene_clipmap: gl31 ES 3.1 min limits (csDistance [4,4,8]) runs cleanly; gl30 drops to Off with 0 compute pipelines
    {
        auto dev31 = std::make_unique<MaskedDevice>(jage::test::try_create_native_device("floor-gl31-clipmap", false), gl31_mask);
        rn::Renderer r31(*dev31);
        std::string error;
        check_msg(r31.init(error), "r31.init clipmap: " + error);
        jage::ecs::World w31;
        rn::TestScene sc31;
        check_msg(rn::build_test_scene(r31, w31, sc31, error), "build_test_scene 31: " + error);
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 64; s.height = 64; s.msaa = 1; s.auto_exposure = false; s.dynamic_gi = true; s.scene_clipmap = rn::SceneClipmapTier::Low;
        std::vector<std::uint8_t> rgba31;
        for (int f = 0; f < 3; ++f) check_msg(r31.render_to_image(w31, s, rgba31, error), "r31 clipmap frame: " + error);
        // texture slots refuse the clipmap (a forced GL class under the mask): its off state
        JAGE_CHECK(r31.stats().scene_clipmap == (rn::refusal_test::skips(*dev31, "gi.scene_clipmap") ? rn::SceneClipmapTier::Off : rn::SceneClipmapTier::Low));
        JAGE_CHECK(dev31->gpu_errors() == 0u);

        auto dev30 = std::make_unique<MaskedDevice>(jage::test::try_create_native_device("floor-gl30-clipmap", false), gl30_mask);
        rn::Renderer r30(*dev30);
        check_msg(r30.init(error), "r30.init clipmap: " + error);
        jage::ecs::World w30;
        rn::TestScene sc30;
        check_msg(rn::build_test_scene(r30, w30, sc30, error), "build_test_scene 30: " + error);
        dev30->reset_counters();
        std::vector<std::uint8_t> rgba30;
        check_msg(r30.render_to_image(w30, s, rgba30, error), "r30 clipmap frame: " + error);
        JAGE_CHECK(r30.stats().scene_clipmap == rn::SceneClipmapTier::Off);
        JAGE_CHECK(dev30->compute_pipelines() == 0u);
        JAGE_CHECK(dev30->forbidden_storage().empty());
        JAGE_CHECK(dev30->gpu_errors() == 0u);
    }

    // 3) water/ocean + water/wake_mips: gl31 compute vs gl30 fragment mode-sum ocean (cascades 0..1 + mip chain) and fragment box wake mips
    {
        auto run_water = [&](const FloorMask& mask, const char* tag, std::vector<std::vector<std::uint16_t>>& cascades, std::vector<std::uint32_t>& sizes,
                             std::vector<float>& disp_chain, std::array<jage::water::WakeLevelRead, 5>& wake_mips, std::uint32_t& compute_pipes, std::vector<std::string>& bad_storage) {
            auto dev = std::make_unique<MaskedDevice>(jage::test::try_create_native_device(tag, false), mask);
            rn::Renderer rnd(*dev);
            std::string error;
            check_msg(rnd.init(error), std::string(tag) + " init: " + error);
            jage::water::attach_renderer(rnd);
            jage::ecs::World world;
            const auto cam = world.create<jage::scene::Transform, rn::Camera>();
            world.get<jage::scene::Transform>(cam)->position = {0.0f, 12.0f, 30.0f};
            world.get<rn::Camera>(cam)->far_plane = 500.0f;
            const auto oc = world.create<jage::scene::Transform, jage::water::Ocean>();
            world.get<jage::water::Ocean>(oc)->preset = jage::water::OceanPreset::Swell;
            world.get<jage::water::Ocean>(oc)->tier = jage::water::OceanTier::Medium;
            jage::water::submit_wake(world, jage::water::steady_wake(0.0, 0.0, 0.0f, 8.0f, 0.0f, 12.0f, 5.0, 12.0f, 3.5f, 0.5f, 0.6f));
            world.advance_tick();
            dev->reset_counters();
            rn::RenderSettings s = rn::test_scene_settings();
            s.width = 64; s.height = 64; s.msaa = 1; s.shadows = false; s.auto_exposure = false; s.sky_gpu_tables = false; s.scene_clipmap = rn::SceneClipmapTier::Off;
            std::vector<std::uint8_t> rgba;
            s.time_seconds = 5.0;
            check_msg(rnd.render_to_image(world, s, rgba, error), std::string(tag) + " render f0: " + error);
            s.time_seconds = 5.1;
            check_msg(rnd.render_to_image(world, s, rgba, error), std::string(tag) + " render f1: " + error);
            check_msg(jage::water::read_cascades(rnd, cascades, sizes, 0), std::string(tag) + " read_cascades failed");
            check_msg(jage::water::read_ocean_buffer(rnd, jage::water::OceanBuffer::DisplacementChain, disp_chain, 0, 0), std::string(tag) + " read DisplacementChain failed");
            for (std::uint32_t m = 0; m < 5; ++m) check_msg(jage::water::read_wake(rnd, 0, wake_mips[m], m), std::string(tag) + " read_wake mip " + std::to_string(m));
            compute_pipes = dev->compute_pipelines();
            bad_storage = dev->forbidden_storage();
            JAGE_CHECK(dev->gpu_errors() == 0u);
            jage::water::detach_renderer(rnd);
        };
        std::vector<std::vector<std::uint16_t>> c31, c30;
        std::vector<std::uint32_t> s31, s30;
        std::vector<float> chain31, chain30;
        std::array<jage::water::WakeLevelRead, 5> w31, w30;
        std::uint32_t cp31 = 0, cp30 = 0;
        std::vector<std::string> bs31, bs30;
        run_water(gl31_mask, "floor-gl31-water", c31, s31, chain31, w31, cp31, bs31);
        run_water(gl30_mask, "floor-gl30-water", c30, s30, chain30, w30, cp30, bs30);
        JAGE_CHECK(cp31 >= 5u);
        JAGE_CHECK(cp30 == 0u);
        check_msg(bs30.empty(), "gl30 water created storage textures: " + join_strings(bs30));
        JAGE_CHECK(c31.size() == 3u && c30.size() == 3u);
        if (c31.size() != 3u || c30.size() != 3u || s31.empty()) return;
        // Sampled cascades (0 and 1): gl31 masked FFT displacement xyz matches gl30 fragment mode sum xyz within half-float rounding.
        float max_ocean_diff = 0.0f;
        for (std::size_t c = 0; c < jage::water::Sampler::kSampledCascades; ++c) {
            JAGE_CHECK(c31[c].size() == c30[c].size() && !c31[c].empty());
            for (std::size_t i = 0; i + 3 < c31[c].size() && i + 3 < c30[c].size(); i += 4) {
                for (std::size_t k = 0; k < 3; ++k) {
                    max_ocean_diff = std::max(max_ocean_diff, std::fabs(half_bits_to_float(c31[c][i + k]) - half_bits_to_float(c30[c][i + k])));
                }
            }
        }
        check_msg(max_ocean_diff < 5e-3f, "water/ocean gl31 compute vs gl30 mode-sum xyz diff too large: " + std::to_string(max_ocean_diff));
        // Unsampled cascade 2 stays zeroed in gl30 mode-sum form.
        float max_c2_gl30 = 0.0f;
        for (const std::uint16_t h : c30[2]) max_c2_gl30 = std::max(max_c2_gl30, std::fabs(half_bits_to_float(h)));
        check_msg(max_c2_gl30 == 0.0f, "water/ocean gl30 cascade 2 must stay zeroed, got " + std::to_string(max_c2_gl30));
        // Displacement mip chain of set 0 (cascades 0 and 1, every mip): xyz matches between csDownsample and fsBox2.
        JAGE_CHECK(chain31.size() == chain30.size() && !chain31.empty());
        const auto align512 = [](std::uint32_t v) { return (v + 511u) / 512u * 512u; };
        const std::uint32_t n0 = s31[0];
        std::vector<std::uint32_t> mip_off(1, 0), mip_pitch;
        for (std::uint32_t l = 0; (n0 >> l) > 0; ++l) {
            const std::uint32_t sz = std::max(1u, n0 >> l);
            const std::uint32_t p = r::texture_copy_pitch(sz * 8u);
            mip_pitch.push_back(p);
            mip_off.push_back(align512(mip_off.back() + p * sz));
        }
        const std::uint32_t stride = mip_off.back();
        const std::size_t chain_bytes = std::size_t{jage::water::Sampler::kSampledCascades} * stride;
        JAGE_CHECK(chain31.size() * sizeof(float) >= chain_bytes && chain30.size() * sizeof(float) >= chain_bytes);
        if (chain31.size() * sizeof(float) < chain_bytes || chain30.size() * sizeof(float) < chain_bytes) return;
        const auto* b31 = reinterpret_cast<const std::uint8_t*>(chain31.data());
        const auto* b30 = reinterpret_cast<const std::uint8_t*>(chain30.data());
        float max_chain_diff = 0.0f;
        for (std::uint32_t c = 0; c < jage::water::Sampler::kSampledCascades; ++c) {
            for (std::size_t l = 0; l < mip_pitch.size(); ++l) {
                const std::uint32_t sz = std::max(1u, n0 >> static_cast<std::uint32_t>(l));
                const std::size_t base = std::size_t{c} * stride + mip_off[l];
                for (std::uint32_t y = 0; y < sz; ++y) {
                    const std::size_t row = base + std::size_t{y} * mip_pitch[l];
                    for (std::uint32_t x = 0; x < sz; ++x) {
                        std::uint16_t h31[4], h30[4];
                        std::memcpy(h31, b31 + row + std::size_t{x} * 8u, 8u);
                        std::memcpy(h30, b30 + row + std::size_t{x} * 8u, 8u);
                        for (int k = 0; k < 3; ++k) max_chain_diff = std::max(max_chain_diff, std::fabs(half_bits_to_float(h31[k]) - half_bits_to_float(h30[k])));
                    }
                }
            }
        }
        check_msg(max_chain_diff < 5e-3f, "water/ocean mip chain gl31 vs gl30 xyz diff too large: " + std::to_string(max_chain_diff));
        for (std::uint32_t m = 1; m < 5; ++m) {
            JAGE_CHECK(w31[m].rgba.size() == w30[m].rgba.size() && !w31[m].rgba.empty());
            float max_wake_diff = 0.0f;
            for (std::size_t i = 0; i < w31[m].rgba.size() && i < w30[m].rgba.size(); ++i) {
                max_wake_diff = std::max(max_wake_diff, std::fabs(w31[m].rgba[i] - w30[m].rgba[i]));
            }
            check_msg(max_wake_diff < 1e-3f, "water/wake_mips mip " + std::to_string(m) + " compute vs fragment diff: " + std::to_string(max_wake_diff));
        }
    }

    // 4) terrain_cdlod: gl31 csTerrainNormals vs gl30 fsTerrainNormals + csTerrainSurface skipped without compute_buffers
    {
        auto run_terrain = [&](const FloorMask& mask, const char* tag, std::vector<float>& normals, std::uint32_t& compute_pipes) {
            auto dev = std::make_unique<MaskedDevice>(jage::test::try_create_native_device(tag, false), mask);
            rn::Renderer rnd(*dev);
            std::string error;
            check_msg(rnd.init(error), std::string(tag) + " init: " + error);
            jage::scene::WorldTerrain wt;
            wt.set = true; wt.samples = 17; wt.base = 0.0; wt.quantum = 0.01;
            wt.layers = {"layer0", "layer1"};
            jage::scene::WorldGrid wg;
            wg.cell = 16.0; wg.count_x = 1; wg.count_z = 1;
            jage::terrain::TerrainMaterial mat;
            mat.layers = jage::terrain::synthetic_layers(2, 16);
            auto tr = jage::terrain::TerrainRenderer::create(rnd, wt, wg, 1, mat, error);
            check_msg(tr != nullptr, std::string(tag) + " TerrainRenderer::create: " + error);
            if (!tr) return;
            std::vector<float> heights(wt.samples * wt.samples, 0.0f);
            for (std::uint32_t z = 0; z < wt.samples; ++z)
                for (std::uint32_t x = 0; x < wt.samples; ++x)
                    heights[z * wt.samples + x] = 2.0f * std::sin(static_cast<float>(x) * 0.3f) + 1.5f * std::cos(static_cast<float>(z) * 0.4f);
            jage::terrain::RenderTile tile;
            check_msg(jage::terrain::bake_tile(wt, 0, 0, heights, {}, tile, error), "bake_tile: " + error);
            check_msg(tr->add(std::move(tile), error), "tr->add: " + error);
            dev->reset_counters();
            std::vector<std::uint32_t> pts;
            for (std::uint32_t z = 0; z < 4; ++z)
                for (std::uint32_t x = 0; x < 4; ++x) { pts.push_back(x * 4); pts.push_back(z * 4); pts.push_back(0); }
            check_msg(tr->read_sample_normals(pts, normals, error), std::string(tag) + " read_sample_normals: " + error);
            compute_pipes = dev->compute_pipelines();
            std::vector<float> surf;
            std::string surf_err;
            const std::uint32_t spts[] = {64, 64, 0, 0};
            JAGE_CHECK(!tr->read_surface(spts, 0, surf, surf_err));
            check_msg(surf_err.find("compute writes buffers") != std::string::npos, std::string(tag) + " expected compute_buffers skip, got: " + surf_err);
            JAGE_CHECK(dev->gpu_errors() == 0u);
        };
        std::vector<float> n31, n30;
        std::uint32_t cp31 = 0, cp30 = 0;
        run_terrain(gl31_mask, "floor-gl31-terrain", n31, cp31);
        run_terrain(gl30_mask, "floor-gl30-terrain", n30, cp30);
        JAGE_CHECK(cp31 == 1u);
        JAGE_CHECK(cp30 == 0u);
        JAGE_CHECK(n31.size() == n30.size() && n31.size() == 48u);
        float max_diff = 0.0f;
        for (std::size_t i = 0; i < n31.size() && i < n30.size(); ++i) max_diff = std::max(max_diff, std::fabs(n31[i] - n30[i]));
        check_msg(max_diff < 1e-5f, "terrain_cdlod gl31 compute vs gl30 fragment normals max diff: " + std::to_string(max_diff));
    }
}

// On GL devices of both classes: the depth pyramid is the texture chain, a lamp's cluster lists come from the job system
// without a compute encoder, and auto exposure meters by the mean.
JAGE_TEST(floor, a_gl_device_of_either_class_takes_the_texture_pyramid_the_job_system_lists_and_the_mean) {
    JobsGuard jobs;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    for (const r::DeviceClass cls : {r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        const std::string name(r::device_class_name(cls));
        std::unique_ptr<r::Device> dev = jage::test::create_gles_device(cls, "the GL forms of the pyramid, the cluster lists and the metering");
        if (dev == nullptr) continue;
        JAGE_CHECK(!dev->capabilities().compute_buffers);
        const bool float_targets = dev->capabilities().hdr_targets;
        {
            rn::Renderer renderer(*dev);
            std::string error;
            check_msg(renderer.init(error), name + " renderer.init: " + error);
            JAGE_CHECK(renderer.depth_pyramid_uses_texture());
            const bool chain = renderer.depth_pyramid_texture_format() != r::Format::Unknown;
            const bool half = renderer.depth_pyramid_texture_format() == r::Format::R16Float;
            if (!chain) std::printf("    %s: no float target for the pyramid, its chain is not read\n", name.c_str());
            // the buffer form is refused by name, with no compute entry compiled for it
            std::vector<float> none;
            const float one[1] = {1.0f};
            JAGE_CHECK(!renderer.read_depth_pyramid(one, 1, 1, none, error) && error.find("read_depth_pyramid_texture") != std::string::npos);
            error.clear();
            // odd sizes, and at 40 x 24 a block and scattered cells of the largest finite depth
            const std::uint32_t sizes[][2] = {{1, 1}, {37, 23}, {320, 180}, {40, 24}};
            for (const auto& size : sizes) {
                if (!chain) break;
                std::uint32_t seed = size[0] * 31u + size[1];
                std::vector<float> depth(static_cast<std::size_t>(size[0]) * size[1]), gpu;
                for (float& z : depth) { seed = seed * 1664525u + 1013904223u; z = 0.1f + static_cast<float>(seed >> 8) / 16777216.0f * 100.0f; }
                if (size[0] == 40) {
                    for (std::size_t i = 0; i < depth.size(); i += 3) depth[i] = std::numeric_limits<float>::max();
                    for (std::size_t y = 0; y < 16; ++y) for (std::size_t x = 0; x < 16; ++x) depth[y * 40 + x] = std::numeric_limits<float>::max();
                }
                rn::DepthPyramidLayout layout;
                check_msg(renderer.read_depth_pyramid_texture(depth, size[0], size[1], gpu, layout, error), name + " read_depth_pyramid_texture: " + error);
                const std::vector<float> cpu = rn::depth_pyramid_texture_cpu(depth, size[0], size[1]);
                JAGE_CHECK(gpu.size() == cpu.size());
                double worst = 0;
                for (std::size_t i = 0; i < cpu.size() && i < gpu.size(); ++i) {
                    const double c = static_cast<double>(cpu[i]), g = static_cast<double>(gpu[i]);
                    // a half float holds no depth above 65504: such a cell is the largest half or infinity
                    if (half && c > 65504.0) worst = std::max(worst, g >= 65504.0 ? 0.0 : 1.0);
                    else worst = std::max(worst, std::fabs(g - c) / std::max(std::fabs(c), 1e-6));
                }
                check_msg(worst < (half ? 2e-3 : 1e-5), name + " texture pyramid " + std::to_string(size[0]) + "x" + std::to_string(size[1]) + " relative error " + std::to_string(worst));
            }
            // a plane under one point light: the lamp reaches some clusters only, so the lists are made, on the job system here
            renderer.bind_mesh(0x7C21001, renderer.meshes().add_primitive("gl-forms/ground", rn::make_plane(8, 1)));
            rn::GpuMaterial grey;
            grey.base_color[0] = grey.base_color[1] = grey.base_color[2] = 0.6f;
            grey.flags = rn::kSimpleLit | rn::kReceiveShadowsOff | rn::kEnvironmentReflectionsOff;
            renderer.bind_material(0x7C21011, renderer.materials().add("gl-forms/grey", grey, "Lit", false, false));
            jage::ecs::World world;
            const jage::ecs::Entity ground = world.create<jage::scene::Transform, rn::MeshRenderer>();
            world.get<rn::MeshRenderer>(ground)->mesh.id = 0x7C21001;
            world.get<rn::MeshRenderer>(ground)->material.id = 0x7C21011;
            const jage::ecs::Entity lamp = world.create<jage::scene::Transform, rn::Light>();
            world.get<jage::scene::Transform>(lamp)->position = {0, 1, 0};
            rn::Light* l = world.get<rn::Light>(lamp);
            l->kind = rn::LightKind::Point; rn::set_reference_intensity(*l, 6); l->range = 4; l->shadows = false;
            const jage::ecs::Entity camera = world.create<jage::scene::Transform, rn::Camera>();
            world.get<jage::scene::Transform>(camera)->position = {0, 3, 4};
            world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-35, 0, 0);
            rn::Camera* c = world.get<rn::Camera>(camera);
            c->fov = 50; c->msaa = 1; c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0.2f, 0.3f, 0.4f, 1};
            world.advance_tick();
            rn::RenderSettings s = rn::test_scene_settings();
            s.width = 64; s.height = 36; s.msaa = 1; s.post = false; s.shadows = false;
            s.contact_shadows = rn::ContactShadowsTier::Off;
            std::vector<std::uint8_t> pixels;
            // the first frames bake the environment, on gl31 with its compute tables
            for (int frame = 0; frame < 3; ++frame) check_msg(renderer.render_to_image(world, s, pixels, error), name + " render_to_image: " + error);
            JAGE_CHECK(renderer.stats().cluster_cpu && !renderer.stats().cluster_cull && dev->frame_stats().compute_encoders == 0u);
            std::vector<std::uint32_t> clusters;
            JAGE_CHECK(renderer.read_clusters(clusters));
            std::size_t with_lamp = 0;
            const std::size_t total = clusters.size() / rn::kClusterStride;
            for (std::size_t k = 0; k < total; ++k) if ((clusters[k * rn::kClusterStride] & 0x7FFFFFFFu) == 1u) ++with_lamp;
            std::printf("    %s: the lamp in %zu of %zu clusters\n", name.c_str(), with_lamp, total);
            JAGE_CHECK(with_lamp > 0 && with_lamp < total);
            // the camera in Auto: the frame meters by the mean's chain, never by the histogram
            c->exposure_mode = rn::ExposureMode::Auto;
            world.advance_tick();
            s.post = true;
            s.auto_exposure = true;
            check_msg(renderer.render_to_image(world, s, pixels, error), name + " render_to_image with auto exposure: " + error);
            // without a float target the frame has no HDR colour to meter
            JAGE_CHECK(!renderer.stats().exposure_histogram && renderer.stats().exposure_mean == float_targets && renderer.stats().exposure_auto == float_targets);
            world.destroy_all();
        }
        JAGE_CHECK(dev->gpu_errors() == 0u);
    }
}

// Both GL classes (gl31 and gl30) draw skin materials in the pre-integrated lookup form with no float target and no split pass.
JAGE_TEST(floor, floor_gl_classes_draw_skin_lookup_without_float_target) {
    JobsGuard jobs;
    auto probe = jage::test::try_create_native_device("floor-skin-probe", false);
    if (!jage::test::require_graphics_device(probe, "floor_gl_classes_draw_skin_lookup_without_float_target")) return;
    probe.reset();

    FloorMask gl31 = es31_min_mask();
    gl31.mask_hdr_targets = true;
    gl31.deny_rgba16f_rt = true;
    gl31.deny_rg11b10f_rt = true;
    FloorMask gl30 = gl31;
    gl30.mask_compute = true;
    gl30.mask_storage_textures = true;

    for (const auto& [name, mask] : std::array<std::pair<const char*, FloorMask>, 2>{{{"gl31", gl31}, {"gl30", gl30}}}) {
        auto dev = make_masked(mask, (std::string("floor-skin-") + name).c_str());
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) continue;
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), std::string(name) + " renderer.init: " + error);
        renderer.bind_mesh(0x7C31001, renderer.meshes().add_primitive("floor-skin-sphere", rn::make_sphere(0.4f, 24, 16)));

        rn::DiffusionProfile prof;
        renderer.materials().bind_diffusion_profile("profiles/floor.diffusion.json", prof, &renderer.textures());
        rn::MaterialAsset skin_mat;
        skin_mat.name = "floor-skin";
        skin_mat.shader = "Lit";
        skin_mat.surface.base_color = {0.82f, 0.56f, 0.44f, 1.0f};
        skin_mat.surface.smoothness = 0.45f;
        skin_mat.surface.skin = true;
        skin_mat.surface.diffusion_profile = sc::intern("profiles/floor.diffusion.json");
        std::vector<std::string> issues;
        const std::uint32_t mat_idx = rn::add_material_asset(renderer.materials(), renderer.textures(), "floor-skin", skin_mat, {}, issues);
        JAGE_CHECK(issues.empty());
        renderer.bind_material(0x7C31011, mat_idx);

        jage::ecs::World world;
        const auto sphere = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<rn::MeshRenderer>(sphere)->mesh.id = 0x7C31001;
        world.get<rn::MeshRenderer>(sphere)->material.id = 0x7C31011;
        const auto sun = world.create<jage::scene::Transform, rn::Light>();
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-25.0f, 35.0f, 0.0f);
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*l, 3.0f);
        l->shadows = false;
        const auto cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 1.8f};
        rn::Camera* c = world.get<rn::Camera>(cam);
        c->fov = 45.0f;
        c->msaa = 1;
        c->clear_flags = rn::CameraClearFlags::SolidColor;
        c->clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
        world.advance_tick();

        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 64; s.height = 64; s.msaa = 1; s.post = false; s.shadows = false; s.scene_hdr = false;
        s.depth_normals_prepass = false;
        s.contact_shadows = rn::ContactShadowsTier::Off;
        s.skin_scatter = rn::SkinScatterTier::High;  // requests screen form; GL class must stay on lookup without float targets
        dev->reset_counters();
        std::vector<std::uint8_t> rgba;
        check_msg(renderer.render_to_image(world, s, rgba, error), std::string(name) + " render_to_image: " + error);
        JAGE_CHECK(renderer.stats().skin_scatter == rn::SkinScatterTier::Lookup);
        JAGE_CHECK(!renderer.stats().forward_skin_pass && !renderer.stats().skin_scatter_pass && renderer.stats().skin_target_bytes == 0u);
        JAGE_CHECK(dev->forbidden_rts().empty());
        JAGE_CHECK(dev->gpu_errors() == 0u);
        // Verify centre pixel drew warm skin (R > G > B > 0).
        const std::size_t mid = (32u * 64u + 32u) * 4u;
        JAGE_CHECK(rgba[mid + 0] > rgba[mid + 1] && rgba[mid + 1] > rgba[mid + 2] && rgba[mid + 2] > 0u);
        world.destroy_all();
    }
}

JAGE_TEST(floor, a_device_with_compute_turned_off_alone_takes_the_forms_without_compute) {
    JobsGuard jobs;
    FloorMask m;
    m.mask_compute = true;
    auto dev = make_masked(m, "floor-compute-off-alone");
    if (!jage::test::require_graphics_device(dev, "a_device_with_compute_turned_off_alone_takes_the_forms_without_compute")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    check_msg(renderer.init(error), "renderer.init: " + error);
    JAGE_CHECK(renderer.depth_pyramid_uses_texture() && dev->compute_pipelines() == 0u);
}

// gl31 and gl30 draw vegetation cells from the CPU stage: one instanced draw a key with its first instance in push word 0 (manual 48)
JAGE_TEST(floor, gl31_and_gl30_draw_cells_from_the_cpu_stage) {
    for (const r::DeviceClass cls : {r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        std::unique_ptr<r::Device> dev = jage::test::create_gles_device(cls, cls == r::DeviceClass::Gl31 ? "gl31 vegetation cells" : "gl30 vegetation cells");
        if (dev == nullptr) continue;
        jage::renderer::Renderer rnd(*dev);
        std::string error;
        jage::vegetation::scene_detail::Meadow m;
        jage::vegetation::scene_detail::MeadowOptions o;
        JAGE_CHECK(rnd.init(error) && jage::vegetation::scene_detail::build_meadow(rnd, o, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); continue; }
        jage::vegetation::scene_detail::look_over(m, 40, 30, 4, 64, 70);
        jage::renderer::RenderSettings s = jage::vegetation::scene_detail::check_settings(160, 90);
        s.shadows = false;
        s.depth_normals_prepass = false;
        std::vector<std::uint8_t> with, without;
        JAGE_CHECK(rnd.render_to_image(m.stage.world, s, with, error));
        const std::uint32_t draws = rnd.stats().vegetation_draws, commands = rnd.stats().vegetation_commands;
        std::uint32_t keys = 0;
        for (const std::uint32_t c : m.cells->camera_lists().counts) keys += c != 0 ? 1u : 0u;
        m.cells->set_drawn(false);
        JAGE_CHECK(rnd.render_to_image(m.stage.world, s, without, error));
        std::size_t plants = 0;
        for (std::size_t i = 0; i + 3 < with.size() && i + 3 < without.size(); i += 4) plants += with[i] != without[i] || with[i + 1] != without[i + 1] || with[i + 2] != without[i + 2] ? 1u : 0u;
        std::printf("    %s: %u camera draws, %u instanced draws for %u keys, %zu plant pixels\n", cls == r::DeviceClass::Gl31 ? "gl31" : "gl30", draws, commands, keys, plants);
        JAGE_CHECK(draws == 2 && commands == keys && keys == 12 && plants > 0);
    }
}

// Terrain Lit under a DBuffer decal on GL devices of both classes: the decal buffers are one array, so the draw fits its units and is made
JAGE_TEST(floor, terrain_lit_takes_the_decal_buffers_on_gl_devices_of_either_class) {
    JobsGuard jobs;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    for (const r::DeviceClass cls : {r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        const std::string name(r::device_class_name(cls));
        std::unique_ptr<r::Device> dev = jage::test::create_gles_device(cls, "Terrain Lit's DBuffer form");
        if (dev == nullptr) continue;
        rn::Renderer renderer(*dev);
        std::string error;
        check_msg(renderer.init(error), name + " renderer.init: " + error);
        jage::ecs::World world;
        rn::UrpShaderScene us;
        check_msg(rn::build_urp_shader_scene(renderer, world, us, error), name + " material layers scene: " + error);
        const rn::RenderSettings settings = rn::urp_shader_scene_settings();
        rn::DecalSettings ds;
        ds.technique = rn::DecalSettings::Technique::DBuffer;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(ds));
        std::vector<std::uint8_t> before, after;
        JAGE_CHECK(renderer.render_to_image(world, settings, before, error));
        std::vector<std::string> issues;
        rn::MaterialAsset red;
        red.shader = "Decal";
        const std::uint32_t md = rn::add_decal_material_asset(renderer.decal_materials(), renderer.textures(), "terrain-decal", red, {}, issues);
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::DecalProjector>()};
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = {4.0f, 2.0f, -9.0f};  // over the terrain patch behind the scene, looking down
        t->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::DecalProjector* d = world.get<rn::DecalProjector>(e);
        d->size = {6, 4, 5};
        d->material.id = 777;
        renderer.bind_decal_material(777, md);
        world.advance_tick();
        const std::uint64_t errors = jage::core::errors_emitted();
        std::size_t changed = 0;
        int frames = 0;
        // the terrain keeps its former form until the driver has linked the one with decals
        for (const jage::test::HangDeadline deadline(300.0); deadline.open() && changed <= 100; ++frames) {
            const bool drawn = renderer.render_to_image(world, settings, after, error) && renderer.stats().dbuffer && renderer.decal_buffer_count() == 3;
            JAGE_CHECK(drawn);
            if (!drawn) break;
            changed = 0;
            for (std::size_t i = 0; i < before.size() && i < after.size(); ++i) changed += before[i] != after[i] ? 1u : 0u;
        }
        const std::uint64_t refused = jage::core::errors_emitted() - errors;
        std::printf("    %s: %llu errors in %d DBuffer frames, %zu bytes changed\n", name.c_str(), static_cast<unsigned long long>(refused), frames, changed);
        JAGE_CHECK(refused == 0 && changed > 100);
    }
}


// GL 3.1 and GL 3.0 draw a terrain-blended impostor (8 2D, 5 array, 1 cube units) and its shadow (2 array units) cleanly with zero GPU errors.
JAGE_TEST(floor, gl31_and_gl30_draw_a_blended_impostor_and_its_shadow_in_8_5_1_units) {
    JobsGuard jobs;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    namespace a = jage::assets;
    namespace tr = jage::terrain;

    a::ImpostorPart rock;
    rock.mesh = rn::make_cube(2.4f);
    rock.surface.base_color[0] = 0.08f; rock.surface.base_color[1] = 0.09f; rock.surface.base_color[2] = 0.11f;
    rock.surface.smoothness = 0.15f;
    a::ImpostorSettings bake;
    bake.frames = 8; bake.frame_size = 64; bake.supersample = 2;
    a::ImpostorBlob blob;
    std::string berr;
    JAGE_CHECK(a::bake_impostor(std::span<const a::ImpostorPart>(&rock, 1), bake, blob, berr));
    blob.terrain_blend[0] = 1.5f; blob.terrain_blend[1] = 1.0f; blob.terrain_blend[2] = 0.6f; blob.terrain_blend[3] = 0.5f;

    for (const r::DeviceClass cls : {r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        const std::string name(r::device_class_name(cls));
        std::unique_ptr<r::Device> dev = jage::test::create_gles_device(cls, "blended impostor 8/5/1 units");
        if (dev == nullptr) continue;
        {
            rn::Renderer renderer(*dev);
            std::string error;
            check_msg(renderer.init(error), name + " renderer.init: " + error);

            jage::scene::WorldTerrain wt;
            wt.set = true; wt.samples = 65; wt.base = -10.0; wt.quantum = 0.001; wt.layers = {"sand"};
            jage::scene::WorldGrid wg;
            wg.cell = 64.0; wg.count_x = 1; wg.count_z = 1;
            tr::WorldTiles tiles;
            JAGE_CHECK(tiles.open_function(wt, wg, [](std::int64_t, std::int64_t, const void*) { return 1.0f; }, nullptr, error));
            tiles.set_quads([](std::int64_t, std::int64_t, const void*) -> std::uint8_t { return 0; }, nullptr);
            tr::TerrainMaterial tmat;
            tr::TerrainLayer sand;
            sand.albedo.width = sand.albedo.height = 16;
            sand.albedo.format = a::PixelFormat::RGBA8;
            sand.albedo.srgb = true;
            sand.albedo.pixels.resize(16 * 16 * 4);
            for (std::size_t i = 0; i < sand.albedo.pixels.size(); i += 4) {
                sand.albedo.pixels[i] = 235; sand.albedo.pixels[i + 1] = 215; sand.albedo.pixels[i + 2] = 110; sand.albedo.pixels[i + 3] = 255;
            }
            sand.tile_x = sand.tile_z = 4.0f;
            tmat.layers.push_back(std::move(sand));
            tmat.compression = tr::LayerCompression::None;
            JAGE_CHECK(tr::bake_colour_map(tiles, tmat, 32, tmat.colour_map, error));
            auto terrain_r = tr::TerrainRenderer::create(renderer, tiles.terrain(), tiles.grid(), 4, tmat, error);
            check_msg(terrain_r != nullptr, name + " terrain create: " + error);
            if (!terrain_r) continue;
            tr::RenderTile tile0;
            JAGE_CHECK(tiles.bake(0, 0, tile0, error) && terrain_r->add(std::move(tile0), error));

            const std::uint32_t mesh_h = renderer.meshes().add_primitive("gl-imp/rock", rock.mesh);
            rn::GpuMaterial m;
            m.base_color[0] = 0.08f; m.base_color[1] = 0.09f; m.base_color[2] = 0.11f;
            m.sampler = renderer.textures().sampler();
            const std::uint32_t mat_h = renderer.materials().add("gl-imp/mat", m, "Lit", false, false);
            a::ImpostorTextures enc;
            JAGE_CHECK(a::encode_impostor_textures(blob, "mobile-etc2", enc, error));
            const std::uint32_t imp_h = renderer.add_impostor("gl-imp/imp", blob, enc, renderer.materials().record(mat_h));
            JAGE_CHECK(imp_h != 0xFFFFFFFFu);

            constexpr std::uint64_t kMeshId = 0x7C2201, kMatId = 0x7C2202;
            renderer.bind_mesh(kMeshId, mesh_h);
            renderer.bind_material(kMatId, mat_h);
            rn::Impostor ic; ic.screen_fraction = 1.0f; ic.frames = 8; ic.frame_size = 64;
            renderer.bind_impostor(rn::impostor_key(kMeshId, kMatId, ic), imp_h);

            jage::ecs::World world;
            const jage::ecs::TypeId et[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::Impostor>()};
            const jage::ecs::Entity obj = world.create(et);
            world.get<jage::scene::Transform>(obj)->position = {32.0f, 2.0f, 32.0f};
            world.get<rn::MeshRenderer>(obj)->mesh.id = kMeshId;
            world.get<rn::MeshRenderer>(obj)->material.id = kMatId;
            *world.get<rn::Impostor>(obj) = ic;
            const jage::ecs::TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
            const jage::ecs::Entity sun = world.create(lt);
            world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-55, 25, 0);
            rn::Light* l = world.get<rn::Light>(sun);
            l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 2.5f); l->shadows = true;
            const jage::ecs::TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
            const jage::ecs::Entity cam = world.create(ct);
            world.get<jage::scene::Transform>(cam)->position = {32.0f, 3.0f, 44.0f};
            world.get<jage::scene::Transform>(cam)->rotation = rn::quat_from_euler_degrees(-4, 0, 0);
            world.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
            world.advance_tick();

            rn::RenderSettings rs = rn::test_scene_settings();
            rs.width = rs.height = 96;
            rs.shadows = true;
            rs.shadow_levels = 1;
            rs.shadow_distance = 40.0f;
            rs.low_forms = true;
            rs.impostor_blend = false;
            rs.impostor_parallax = false;
            rs.impostor_march_steps = 0;
            rs.terrain = true;
            rs.terrain_sample = rn::TerrainSample::Colour;
            std::vector<std::uint8_t> img_on, img_off;
            check_msg(renderer.render_to_image(world, rs, img_on, error), name + " blended impostor: " + error);
            JAGE_CHECK(renderer.stats().impostors == 1 && renderer.stats().impostor_shadow_draws >= 1);
            rs.terrain_sample = rn::TerrainSample::Off;
            check_msg(renderer.render_to_image(world, rs, img_off, error), name + " unblended impostor: " + error);
            std::size_t diff_px = 0;
            for (std::size_t i = 0; i < img_on.size(); i += 4)
                if (std::abs(static_cast<int>(img_on[i]) - static_cast<int>(img_off[i])) > 12) ++diff_px;
            std::printf("    %s: impostors=%u shadow_draws=%u blended_pixels=%zu\n", name.c_str(), renderer.stats().impostors, renderer.stats().impostor_shadow_draws, diff_px);
            JAGE_CHECK(diff_px > 20);
            world.destroy_all();
        }
        JAGE_CHECK(dev->gpu_errors() == 0u);
    }
}

namespace {
struct StoreErrors {
    std::uint32_t count = 0;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Error && d.message.starts_with("instance store:"))
            ++static_cast<StoreErrors*>(user)->count;
    }
};

rn::StoreRangeTest::Upload upload_store(MaskedDevice& device, rn::Renderer& renderer, std::uint32_t records, unsigned errors) {
    device.begin_frame();
    jage::rendergraph::Graph graph(device);
    graph.begin();
    StoreErrors seen;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink(&StoreErrors::sink, &seen);
    const auto result = rn::StoreRangeTest::upload(renderer, graph, records);
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(seen.count == errors);
    if (result.buffer.valid()) {
        const bool compiled = graph.compile();
        JAGE_CHECK(compiled);
        if (compiled) graph.execute();
    }
    device.end_frame();
    device.wait_idle();
    std::printf("    requested %u, submitted %u, unreachable %u, errors %u\n", records, result.draws, result.missing, seen.count);
    return result;
}
}  // namespace

JAGE_TEST(cullgpu, a_d3d12_uma_store_uses_physical_memory_instead_of_the_dedicated_reservation) {
    auto inner = jage::test::try_create_native_device("jage-store-uma", true);
    if (!jage::test::require_graphics_device(inner, "instance store")) return;
    MaskedDevice device(std::move(inner), {});
    device.store_memory(128ull << 20);
    device.d3d12_memory(false);
    {
        rn::Renderer discrete(device);
        JAGE_CHECK(rn::StoreRangeTest::memory_limit(discrete) == 32ull << 20);
    }
    device.d3d12_memory(true);
    rn::Renderer unified(device);
    const auto physical = jage::platform::physical_memory_bytes();
    const auto limit = rn::StoreRangeTest::memory_limit(unified);
    std::printf("    D3D12 UMA, 128 MiB dedicated, %llu physical, %llu store limit\n", static_cast<unsigned long long>(physical), static_cast<unsigned long long>(limit));
    JAGE_CHECK(limit == (physical != 0 ? physical : 2ull << 30) / 4);
    device.d3d12_memory(true, limit / 2);
    JAGE_CHECK(rn::StoreRangeTest::memory_limit(unified) == limit / 2);
    device.d3d12_memory(true, limit * 2);
    JAGE_CHECK(rn::StoreRangeTest::memory_limit(unified) == limit);
}

JAGE_TEST(cullgpu, a_capped_store_keeps_its_resident_records_between_frames) {
    auto inner = jage::test::try_create_native_device("jage-store-stable", true);
    if (!jage::test::require_graphics_device(inner, "instance store")) return;
    MaskedDevice device(std::move(inner), {});
    const auto divisor = device.capabilities().backend == r::Backend::Gles ? 12u : 4u;
    device.store_memory(8 * 256 * divisor);
    rn::Renderer renderer(device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::TestScene scene;
    JAGE_CHECK(rn::build_test_scene(renderer, world, scene, error));
    auto settings = rn::test_scene_settings();
    settings.msaa = 1;
    settings.post = settings.shadows = false;
    settings.cull_stage = rn::CullStage::Cpu;
    namespace sg = jage::shadergraph;
    const auto graph = sg::new_graph("jage-capped/lit", sg::TargetMaterial::Lit);
    auto material = sg::default_material(graph, "jage-capped/lit", "lit");
    material.set("textures", jage::core::json::Value(jage::core::json::Object{}));
    std::vector<std::string> issues;
    const auto index = rn::add_graph_material(renderer.materials(), renderer.textures(), "jage-capped/lit", graph, "jage-capped/lit", material, {}, sg::GenerateOptions{}, issues);
    JAGE_CHECK(issues.empty() && index != 0xFFFFFFFFu);
    rn::DrawParams draw;
    draw.mesh = 80200; draw.material = 80201; draw.shadow_casting_mode = rn::ShadowCastingMode::Off;
    renderer.bind_mesh(draw.mesh, scene.mesh_cube);
    renderer.bind_material(draw.material, index);
    const auto buffer = renderer.create_draw_buffer("jage-capped-data", 1, 16);
    const rn::IndirectCommand command{0, 1, 0, 0, 0};
    StoreErrors seen;
    const auto frame = [&](bool transient = false) {
        world.advance_tick();
        if (transient) JAGE_CHECK(renderer.draw_mesh_indirect(draw, buffer, {&command, 1}, rn::Mat4::translation(0, 2, 1)));
        std::vector<std::uint8_t> pixels;
        void* user = nullptr;
        const auto previous = jage::core::diagnostic_sink(&user);
        jage::core::set_diagnostic_sink(&StoreErrors::sink, &seen);
        const bool drawn = renderer.render_to_image(world, settings, pixels, error);
        jage::core::set_diagnostic_sink(previous, user);
        JAGE_CHECK(drawn && !pixels.empty());
        const auto& stats = renderer.stats();
        std::printf("    store errors %u, attempts %u, missing %u, record bytes %llu\n", seen.count, device.store_attempts,
                    stats.store_unreachable, static_cast<unsigned long long>(stats.store_bytes));
        return pixels;
    };
    const auto first = frame();
    const auto missing = renderer.stats().store_unreachable;
    const auto attempts = device.store_attempts;
    JAGE_CHECK(missing != 0 && seen.count == 1 && renderer.stats().store_bytes == 8 * sizeof(rn::GpuInstance));
    JAGE_CHECK(frame() == first);
    JAGE_CHECK(seen.count == 1 && renderer.stats().store_unreachable == missing);
    JAGE_CHECK(device.store_attempts == attempts && !renderer.stats().store_remade && renderer.stats().store_bytes == 0);
    const auto vary = [&] {
        const auto before = device.store_attempts;
        for (const bool transient : {true, false}) {
            JAGE_CHECK(frame(transient) == first);
            const auto& stats = renderer.stats();
            const auto count = transient ? 1u : 0u;
            JAGE_CHECK(stats.store_frame_records == count && stats.store_unreachable == missing + count);
            JAGE_CHECK(seen.count == 1 && device.store_attempts == before);
            JAGE_CHECK(!stats.store_remade && stats.store_bytes == 0);
        }
    };
    vary();
    device.fail_store = true;
    device.store_memory(64ull << 20);
    JAGE_CHECK(frame() == first && device.store_attempts == attempts + 1);
    vary();
    device.fail_store = false;
    device.store_memory(128ull << 20);
    (void)frame();
    JAGE_CHECK(seen.count == 1 && renderer.stats().store_unreachable == 0);
    device.store_memory(8 * 256 * divisor);
    JAGE_CHECK(frame() == first);
    JAGE_CHECK(seen.count == 2 && renderer.stats().store_unreachable == missing);
    JAGE_CHECK(renderer.destroy_draw_buffer(buffer));
}

JAGE_TEST(cullgpu, a_failed_store_allocation_keeps_the_resident_draws_and_retries) {
    auto inner = jage::test::try_create_native_device("jage-store-failure", true);
    if (!jage::test::require_graphics_device(inner, "instance store")) return;
    MaskedDevice device(std::move(inner), {});
    rn::Renderer renderer(device);
    device.fail_store = true;
    const auto cold = upload_store(device, renderer, 4, 1);
    JAGE_CHECK(!cold.ok && !cold.buffer.valid() && cold.draws == 0 && cold.missing == 4);
    device.fail_store = false;
    const auto attempts = device.store_attempts;
    const auto failed = upload_store(device, renderer, 4, 0);
    JAGE_CHECK(!failed.ok && failed.missing == 4 && device.store_attempts == attempts);
    rn::StoreRangeTest::advance(renderer, 58);
    const auto warm = upload_store(device, renderer, 4, 0);
    JAGE_CHECK(warm.ok && warm.draws == 4);
    device.fail_store = true;
    const auto growth = upload_store(device, renderer, 8, 1);
    JAGE_CHECK(!growth.ok && growth.buffer == warm.buffer && growth.draws == 4 && growth.missing == 4);
    device.fail_store = false;
    const auto growth_attempts = device.store_attempts;
    const auto held = upload_store(device, renderer, 8, 0);
    JAGE_CHECK(!held.ok && held.buffer == warm.buffer && held.missing == 4 && device.store_attempts == growth_attempts);
    rn::StoreRangeTest::advance(renderer, 58);
    const auto retry = upload_store(device, renderer, 8, 0);
    JAGE_CHECK(retry.ok && retry.draws == 8 && retry.missing == 0);
}

JAGE_TEST(cullgpu, the_store_never_requests_more_than_its_device_budget) {
    auto inner = jage::test::try_create_native_device("jage-store-budget", true);
    if (!jage::test::require_graphics_device(inner, "instance store")) return;
    MaskedDevice device(std::move(inner), {});
    const auto stride = std::lcm<std::uint64_t>(256, device.capabilities().storage_offset_alignment);
    const auto budget = 3 * stride + 256;
    device.store_memory(budget * (device.capabilities().backend == r::Backend::Gles ? 12 : 4));
    rn::Renderer renderer(device);
    const auto result = upload_store(device, renderer, 8, 1);
    JAGE_CHECK(!result.ok && result.draws == 4 && result.missing == 4 && result.buffer.valid());
    JAGE_CHECK(device.store_largest == budget && renderer.store_layout().buffer_bytes == budget);
    const auto attempts = device.store_attempts;
    const auto fewer = upload_store(device, renderer, 4, 0);
    JAGE_CHECK(!fewer.ok && fewer.draws == 4 && fewer.missing == 0 && device.store_attempts == attempts);
    rn::StoreRangeTest::advance(renderer, 58);
    const auto shrunk = upload_store(device, renderer, 4, 0);
    JAGE_CHECK(shrunk.ok && shrunk.draws == 4 && device.store_attempts == attempts + 1);
}

JAGE_TEST(cullgpu, a_partly_resident_store_draws_the_same_prefix_on_both_stages) {
    auto inner = jage::test::try_create_native_device("jage-store-prefix", true);
    if (!jage::test::require_graphics_device(inner, "instance store")) return;
    MaskedDevice device(std::move(inner), {});
    rn::Renderer renderer(device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::TestScene scene;
    JAGE_CHECK(rn::build_test_scene(renderer, world, scene, error));
    auto settings = rn::test_scene_settings();
    settings.msaa = 1;
    settings.post = settings.shadows = false;
    settings.indirect = device.capabilities().indirect_draws;
    const auto divisor = device.capabilities().backend == r::Backend::Gles ? 12u : 4u;
    auto budget = std::uint64_t{8 * 256};
    device.store_memory(budget / 2 * divisor);
    const auto frame = [&](rn::CullStage stage, std::uint32_t resident) {
        world.advance_tick();
        settings.cull_stage = stage;
        std::vector<std::uint8_t> pixels;
        StoreErrors seen;
        void* user = nullptr;
        const auto previous = jage::core::diagnostic_sink(&user);
        jage::core::set_diagnostic_sink(&StoreErrors::sink, &seen);
        const bool drawn = renderer.render_to_image(world, settings, pixels, error);
        jage::core::set_diagnostic_sink(previous, user);
        JAGE_CHECK(drawn && !pixels.empty());
        const auto& stats = renderer.stats();
        std::printf("    partial store, GPU %u, %u live, %u missing, %u errors\n", unsigned(stats.gpu_cull),
                    unsigned(stats.store_records), unsigned(stats.store_unreachable), seen.count);
        JAGE_CHECK(stats.gpu_cull == (stage == rn::CullStage::Gpu && resident > 0));
        JAGE_CHECK(seen.count == (resident == 0 ? 1u : 0u) && stats.store_unreachable != 0 && stats.store_unreachable + resident == stats.store_records);
        JAGE_CHECK(renderer.store_layout().buffer_bytes == (resident == 0 ? 0 : budget));
        return pixels;
    };
    device.fail_store = true;
    const auto empty = frame(rn::gpu_cull_capable(device.capabilities()) ? rn::CullStage::Gpu : rn::CullStage::Cpu, 0);
    device.fail_store = false;
    device.store_memory(budget * divisor);
    const auto cpu = frame(rn::CullStage::Cpu, 8);
    JAGE_CHECK(empty != cpu);
    if (rn::gpu_cull_capable(device.capabilities())) JAGE_CHECK(frame(rn::CullStage::Gpu, 8) == cpu);
    settings.shadows = true;
    settings.shadow_levels = 4;
    settings.sun_shadow_cache = settings.local_shadow_cache = false;
    budget = 8 * 384;
    device.store_memory(budget * divisor);
    const auto casters = frame(rn::CullStage::Cpu, 8);
    if (rn::gpu_cull_capable(device.capabilities())) JAGE_CHECK(frame(rn::CullStage::Gpu, 8) == casters);
    settings.shadows = false;
    rn::StoreRangeTest::limit(renderer, 512);
    const auto alignment = std::lcm<std::uint64_t>(256, device.capabilities().storage_offset_alignment);
    budget = 5 * ((512 + alignment - 1) / alignment * alignment) + 512;
    device.store_memory(budget * divisor);
    const auto ranges = frame(rn::CullStage::Cpu, 12);
    if (rn::gpu_cull_capable(device.capabilities())) JAGE_CHECK(frame(rn::CullStage::Gpu, 12) == ranges);
}

JAGE_TEST(floor, window_0_is_the_empty_sets_on_texture_slots) {
    const auto check = [](r::Device& device) {
        const r::Capabilities& caps = device.capabilities();
        rn::MaterialStore materials(device);
        rn::WindowRegistry& registry = *materials.window_registry();
        JAGE_CHECK(registry.per_set());
        std::vector<r::TextureHandle> textures;
        std::vector<std::uint32_t> index;
        for (int i = 0; i < 10; ++i) {
            r::TextureDesc td;
            td.type = i == 0 ? r::TextureType::TextureCube : r::TextureType::Texture2D;
            td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            td.residency = r::BindlessResidency::Window;
            textures.push_back(device.create_texture(td));
            index.push_back(device.bindless_index(textures.back()));
        }
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        std::vector<std::uint32_t*> fields;
        for (std::uint32_t& i : index) fields.push_back(&i);
        std::uint32_t held = rn::WindowRegistry::kAnyWindow;
        const std::uint32_t first = registry.place(fields, rn::WindowRegistry::Holder::Material, rn::WindowRegistry::kAnyWindow, &held);
        std::uint32_t none = 0;
        std::uint32_t* empty_fields[] = {&none};
        std::uint32_t empty_held = 7;
        const std::uint32_t empty = registry.place(empty_fields, rn::WindowRegistry::Holder::Material, rn::WindowRegistry::kAnyWindow, &empty_held);
        JAGE_CHECK(first == 1 && held == first && r::bindless_window(index[0], caps) == first);
        JAGE_CHECK(empty == 0 && empty_held == rn::WindowRegistry::kAnyWindow && registry.holders(0) == 0);
        JAGE_CHECK(device.bindless_free(0) == caps.window_handles && jage::core::diagnostic_counts().error == errors);
        registry.drop(first);
        for (const r::TextureHandle h : textures) device.destroy(h);
    };
    r::DeviceTable slots;
    slots.capabilities.binding = r::BindingModel::TextureSlots;
    slots.capabilities.window_first = 256;
    slots.capabilities.window_handles = 16;
    r::DeviceDesc desc;
    desc.prefer_native = false;
    desc.table = &slots;
    const auto stand_in = r::create_device(desc);
    JAGE_CHECK(stand_in != nullptr);
    if (stand_in) check(*stand_in);
    for (const r::DeviceClass cls : {r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        if (auto dev = jage::test::create_gles_device(cls, "the empty window of texture slots")) check(*dev);
    }
}
