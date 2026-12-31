// Upscaler mode, fallback and temporal history checks.
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/renderer/upscaler.hpp"
#include "jage/renderer/upscaler_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "../../rhi/tests/forwarding_device.hpp"
#include "../src/upscaler_internal.hpp"

namespace rn = jage::renderer;
namespace r = jage::rhi;

namespace {
// Hardware D3D12 allows 0.05 percent of pixels beyond 8 levels and none beyond 32.
constexpr std::size_t kUpscaledPixelsPerMillion = 500;
constexpr std::uint32_t kIntelVendor = 0x8086;
bool upscaled_frame_holds(const jage::test::ReferenceDifference& d, jage::test::ReferenceAdapter adapter, std::size_t frame_bytes) {
    if (adapter != jage::test::ReferenceAdapter::Hardware) return d.holds;
    return d.beyond == 0 && d.pixels <= frame_bytes / 4 * kUpscaledPixelsPerMillion / 1000000;
}

struct Gpu {
    std::unique_ptr<r::Device> dev;
    bool start() {
        dev = jage::test::try_create_native_device("upscaler-tests", true);
        if (!jage::test::require_graphics_device(dev, "upscalers")) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        return true;
    }
    ~Gpu() { if (jage::jobs::started()) jage::jobs::stop(); }
};

// FSR on this device, else the refusal and true for a skip
bool fsr_skips(const r::Device& dev) {
    const std::string why = rn::upscaler_refusal(dev.capabilities(), rn::UpscalerBackend::Fsr);
    if (!why.empty()) std::printf("    %s: skipped\n", why.c_str());
    return !why.empty() || !rn::temporal_capable(dev.capabilities());
}

}  // namespace

JAGE_TEST(upscaler, every_mode_maps_to_its_vendors_scale) {
    using B = rn::UpscalerBackend;
    using M = rn::UpscalerMode;
    const std::array<M, 5> modes{M::NativeAa, M::Quality, M::Balanced, M::Performance, M::UltraPerformance};
    const std::array<float, 5> fsr{1.0f, 1.5f, 1.7f, 2.0f, 3.0f}, xess{1.0f, 1.7f, 2.0f, 2.3f, 3.0f};
    for (std::size_t i = 0; i < modes.size(); ++i) {
        JAGE_CHECK(rn::upscaler_ratio(B::Fsr, modes[i]) == fsr[i]);
        JAGE_CHECK(rn::upscaler_ratio(B::Xess, modes[i]) == xess[i]);
        JAGE_CHECK(rn::upscaler_ratio(B::None, modes[i]) == 1.0f);
        JAGE_CHECK(rn::parse_upscaler_mode(rn::upscaler_mode_name(modes[i])) == modes[i]);
    }
    JAGE_CHECK(rn::upscaler_render_side(1920, B::Fsr, M::Quality) == 1280 && rn::upscaler_render_side(1080, B::Fsr, M::Quality) == 720);
    JAGE_CHECK(rn::upscaler_render_side(1920, B::Fsr, M::Performance) == 960 && rn::upscaler_render_side(1280, B::Fsr, M::UltraPerformance) == 427);
    JAGE_CHECK(rn::upscaler_render_side(1920, B::Xess, M::Quality) == 1130 && rn::upscaler_render_side(320, B::Xess, M::Quality) == 189 && rn::upscaler_render_side(1080, B::Xess, M::UltraPerformance) == 360 && rn::upscaler_render_side(800, B::Xess, M::Performance) == 348);
    // FSR biases one level below XeSS's log2(render / display)
    JAGE_CHECK(rn::upscaler_mip_bias(B::Xess, 1280, 1920) < -0.58f && rn::upscaler_mip_bias(B::Xess, 1280, 1920) > -0.59f && rn::upscaler_mip_bias(B::Xess, 1920, 1920) == 0.0f);
    JAGE_CHECK(rn::upscaler_mip_bias(B::Fsr, 1280, 1920) < -1.58f && rn::upscaler_mip_bias(B::Fsr, 1280, 1920) > -1.59f && rn::upscaler_mip_bias(B::Fsr, 1920, 1920) == -1.0f);
    // the jitter phases per mode, uncapped for the upscalers: 72 at 3.0x, while plain TAA keeps its 64
    const std::array<std::uint32_t, 5> fsr_phases{8, 18, 23, 32, 72}, xess_phases{8, 24, 32, 43, 72};
    for (std::size_t i = 0; i < modes.size(); ++i) {
        const std::uint32_t fr = rn::upscaler_render_side(1920, B::Fsr, modes[i]), xr = rn::upscaler_render_side(1920, B::Xess, modes[i]);
        const std::uint32_t fp = rn::upscaler_jitter_phases(B::Fsr, fr, 1920), xp = rn::upscaler_jitter_phases(B::Xess, xr, 1920);
        if (fp != fsr_phases[i] || xp != xess_phases[i]) std::printf("    %s: fsr %u phases at %u, xess %u at %u\n", std::string(rn::upscaler_mode_name(modes[i])).c_str(), fp, fr, xp, xr);
        JAGE_CHECK(fp == fsr_phases[i] && xp == xess_phases[i]);
    }
    const rn::FrameSizes third_sizes{640, 360, 1920, 1080};
    JAGE_CHECK(rn::temporal_jitter(71, third_sizes, rn::upscaler_jitter_phases(B::Fsr, 640, 1920)).phase == 71 && rn::temporal_jitter(0, third_sizes).phases == 64);
    // an upscaler's mode reaches below render.scale's floor, down to a third
    rn::RenderSettings s;
    s.upscaler = B::Fsr;
    s.render_scale = rn::upscaler_scale(B::Fsr, M::UltraPerformance);
    const std::array<std::uint32_t, 2> third = rn::render_scale_size(s, 1920, 1080);
    JAGE_CHECK(third[0] == 640 && third[1] == 360);
    s.upscaler = B::None;
    const std::array<std::uint32_t, 2> floor = rn::render_scale_size(s, 1920, 1080);
    JAGE_CHECK(floor[0] > 640);
    // the settings keys round-trip, an unknown backend is an issue
    std::vector<std::string> issues;
    rn::RenderSettings parsed;
    jage::core::json::Value v;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(R"({"upscaler":"xess","upscaler_mode":"ultra_performance"})", v, pe));
    rn::render_settings_from_json(v, parsed, issues);
    JAGE_CHECK(issues.empty() && parsed.upscaler == B::Xess && parsed.upscaler_mode == M::UltraPerformance);
    const jage::core::json::Value out = rn::render_settings_to_json(parsed);
    JAGE_CHECK(out.find("upscaler") != nullptr && out.find("upscaler")->as_string() == "xess");
    JAGE_CHECK(jage::core::json::parse(R"({"upscaler":"dlss"})", v, pe));
    rn::render_settings_from_json(v, parsed, issues);
    JAGE_CHECK(issues.size() == 1);
    JAGE_CHECK(!rn::parse_upscaler("dlss").has_value());
}

JAGE_TEST(upscaler, webgpu_declines_native_upscalers_even_with_compute) {
    using B = rn::UpscalerBackend;
    r::Capabilities web;
    web.backend = r::Backend::WebGpu;
    web.compute = web.storage_textures = web.hdr_targets = true;
    web.max_compute_invocations = 256;
    web.max_compute_shared_bytes = 16384;
    std::string reason;
    JAGE_CHECK(rn::resolve_upscaler(web, B::Fsr, reason) == B::None && reason.find("WebGPU") != std::string::npos);
    JAGE_CHECK(rn::resolve_upscaler(web, B::Xess, reason) == B::None && reason.find("WebGPU") != std::string::npos);
}

JAGE_TEST(upscaler, the_fallback_chain_names_each_refusal) {
    using B = rn::UpscalerBackend;
    r::Capabilities metal;
    metal.backend = r::Backend::Metal;
    metal.compute = metal.storage_textures = metal.hdr_targets = true;
    metal.max_compute_invocations = 1024; metal.max_compute_shared_bytes = 32768;
    std::string reason;
    JAGE_CHECK(rn::resolve_upscaler(metal, B::Xess, reason) == B::Fsr);
    std::printf("    metal: %s\n", reason.c_str());
    JAGE_CHECK(reason == "XeSS runs on D3D12 on Windows only, this device is metal");
    JAGE_CHECK(rn::resolve_upscaler(metal, B::Fsr, reason) == B::Fsr && reason.empty());
    r::Capabilities gles = metal;
    gles.backend = r::Backend::Gles;
    JAGE_CHECK(rn::resolve_upscaler(gles, B::Xess, reason) == B::None);
    std::printf("    gles: %s\n", reason.c_str());
    JAGE_CHECK(reason == "XeSS runs on D3D12 on Windows only, this device is gles; FSR has no form on the GL path");
    r::Capabilities small = metal;
    small.max_compute_invocations = 128;
    JAGE_CHECK(rn::resolve_upscaler(small, B::Fsr, reason) == B::None && reason.find("256 threads") != std::string::npos);
    r::Capabilities d3d12 = metal;
    d3d12.backend = r::Backend::D3D12;
    const B on_d3d12 = rn::resolve_upscaler(d3d12, B::Xess, reason);
    std::printf("    d3d12: %s%s%s\n", std::string(rn::upscaler_name(on_d3d12)).c_str(), reason.empty() ? "" : ": ", reason.c_str());
    JAGE_CHECK(on_d3d12 == B::Xess ? reason.empty() : (on_d3d12 == B::Fsr && !reason.empty()));
    // the quality surface names the fallback as a capability source with its reason
    const std::string json = rn::upscaler_status_json(rn::UpscalerStatus{B::Xess, B::Fsr, rn::UpscalerMode::Balanced, 1.7f, 0, 0, 0, 0, 0, 0, false, 0, 0, "XeSS runs on D3D12 on Windows only, this device is metal"});
    jage::core::json::Value parsed;
    jage::core::json::ParseError parse_error;
    JAGE_CHECK(jage::core::json::parse(json, parsed, parse_error));
    const jage::core::json::Value* active = parsed.find("active");
    const jage::core::json::Value* why = parsed.find("reason");
    JAGE_CHECK(active != nullptr && active->as_string() == "fsr" && why != nullptr && why->as_string().find("this device is metal") != std::string::npos);
}

JAGE_TEST(upscaler, a_tier_keeps_its_mode_when_the_device_changes_the_backend) {
    jage::core::json::Value project;
    jage::core::json::ParseError error;
    JAGE_CHECK(jage::core::json::parse(R"({"quality":{"tiers":{"low":{"upscaler":"xess","upscaler_mode":"balanced"}}}})", project, error));
    rn::QualityRequest q;
    q.project_settings = &project;
    q.tier = "low";
    const rn::QualityResolution asked = rn::resolve_quality(q);
    JAGE_CHECK(asked.settings.upscaler == rn::UpscalerBackend::Xess && rn::renderer_key_source(asked, "upscaler") == rn::QualitySource::ProjectTier);
    r::Capabilities metal;
    metal.backend = r::Backend::Metal;
    metal.compute = metal.storage_textures = metal.hdr_targets = metal.independent_blend = true;
    metal.max_compute_invocations = 1024;
    metal.max_compute_shared_bytes = 32768;
    q.capabilities = &metal;
    const rn::QualityResolution actual = rn::resolve_quality(q);
    JAGE_CHECK(actual.settings.upscaler == rn::UpscalerBackend::Fsr && rn::renderer_key_source(actual, "upscaler") == rn::QualitySource::Capability);
    JAGE_CHECK(actual.settings.upscaler_mode == rn::UpscalerMode::Balanced && rn::renderer_key_source(actual, "upscaler_mode") == rn::QualitySource::ProjectTier);
    std::string reason;
    for (const rn::ResolvedFeature& f : actual.features) if (f.key != nullptr && f.key->key == "render.upscaler") reason = f.state.reason;
    JAGE_CHECK(reason.find("XeSS") != std::string::npos && reason.find("this device is metal") != std::string::npos);
}

JAGE_TEST(upscaler, an_explicit_scale_requires_an_fsr_scene_and_no_mode) {
    for (const std::string_view scale : {"0.49", "1.01", "nan", "0.77x"})
        JAGE_CHECK(rn::cmd_render_upscaler(std::array<std::string_view, 5>{"upscaler", "--scene", "still", "--scale", scale}) == 2);
    JAGE_CHECK(rn::cmd_render_upscaler(std::array<std::string_view, 3>{"upscaler", "--scale", "0.77"}) == 2);
    JAGE_CHECK(rn::cmd_render_upscaler(std::array<std::string_view, 7>{"upscaler", "--scene", "still", "--scale", "0.77", "--mode", "quality"}) == 2);
    JAGE_CHECK(rn::cmd_render_upscaler(std::array<std::string_view, 7>{"upscaler", "--scene", "still", "--scale", "0.77", "--backend", "xess"}) == 2);
}

JAGE_TEST(upscaler_gpu, projection_and_mode_choose_the_render_size_sampler_bias_and_still) {
    Gpu g;
    if (!g.start() || fsr_skips(*g.dev)) return;
    struct Size final : rn::RendererFeature {
        std::uint32_t width = 0, height = 0;
        std::string_view name() const noexcept override { return "before-upscaling"; }
        rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::BeforeRenderingPostProcessing; }
        void record(rn::FeatureFrame& frame) override { width = frame.width; height = frame.height; }
    };
    struct Tracker final : r::testing::ForwardingDevice {
        Tracker(std::unique_ptr<r::Device> dev, r::Capabilities native) : ForwardingDevice(std::move(dev), "history"), caps(std::move(native)) {}
        const r::Capabilities& capabilities() const noexcept override { return caps; }
        r::Capabilities caps;
        using ForwardingDevice::destroy;
        r::TextureHandle history;
        r::TextureHandle create_texture(const r::TextureDesc& d, std::span<const std::uint8_t> data) override {
            const auto h = ForwardingDevice::create_texture(d, data);
            if (d.name == "fsr-upscaled-1") history = h;
            return h;
        }
        void destroy(r::TextureHandle h) override {
            if (history == h) history = {};
            ForwardingDevice::destroy(h);
        }
    };
    const auto caps = g.dev->capabilities();
    Tracker tracked(std::move(g.dev), caps);
    rn::Renderer renderer(tracked);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    auto feature = std::make_unique<Size>();
    const Size* size = feature.get();
    renderer.add_feature(std::move(feature));
    jage::ecs::World world;
    rn::AaScene scene;
    JAGE_CHECK(rn::build_aa_scene(renderer, world, rn::AaSceneKind::Edge, {}, 384, 216, scene, error));
    auto settings = rn::aa_scene_settings(384, 216);
    settings.render_scale = 0.75f;
    settings.upscaler = rn::UpscalerBackend::Fsr;
    settings.upscaler_mode = rn::UpscalerMode::UltraPerformance;
    settings.mip_bias = rn::kMipBiasAuto;
    std::vector<float> pixels;
    const auto frame = [&] { JAGE_CHECK(renderer.render_to_float(world, settings, pixels, error)); };
    frame();
    const auto& status = renderer.upscaler_status();
    JAGE_CHECK(status.active == rn::UpscalerBackend::Fsr && size->width == 128 && size->height == 72);
    JAGE_CHECK(renderer.still_frames() >= 72);
    frame();
    JAGE_CHECK(!status.reset && renderer.stats().history_valid);
    settings.upscaler_mode = rn::UpscalerMode::NativeAa;
    frame();
    JAGE_CHECK(status.reset && size->width == 384 && size->height == 216);
    JAGE_CHECK(renderer.texture_lod_bias() == -1.0f);
    settings.width = 320;
    settings.height = 180;
    frame();
    JAGE_CHECK(status.reset && status.display_width == 320 && status.display_height == 180);
    settings.upscaler_mode = rn::UpscalerMode::Performance;
    world.get<rn::Camera>(scene.camera)->orthographic = true;
    frame();
    std::printf("    orthographic %ux%u, bias %.3f, active %s\n", size->width, size->height,
                static_cast<double>(renderer.texture_lod_bias()), std::string(rn::upscaler_name(status.active)).c_str());
    JAGE_CHECK(size->width == 240 && size->height == 135);
    JAGE_CHECK(std::fabs(renderer.texture_lod_bias() - std::log2(0.75f)) < 1e-6f);
    JAGE_CHECK(status.active == rn::UpscalerBackend::None && status.requested == rn::UpscalerBackend::Fsr);
    JAGE_CHECK(status.reason.find("orthographic") != std::string::npos && status.jitter_phases == 0);
    world.get<rn::Camera>(scene.camera)->orthographic = false;
    frame();
    JAGE_CHECK(status.active == rn::UpscalerBackend::Fsr && status.reset && status.bytes > 0);
    JAGE_CHECK(tracked.history.valid());
    settings.upscaler = rn::UpscalerBackend::None;
    settings.aa_method = rn::AaMethod::Temporal;
    frame();
    JAGE_CHECK(!tracked.history.valid());
    JAGE_CHECK(renderer.stats().aa_method == static_cast<std::uint32_t>(rn::AaMethod::Temporal) && !renderer.stats().history_valid);
    settings.upscaler = rn::UpscalerBackend::Fsr;
    frame();
    JAGE_CHECK(status.active == rn::UpscalerBackend::Fsr && status.reset);
}

JAGE_TEST(upscaler_gpu, a_second_camera_leaves_the_frame_cameras_history_alone) {
    Gpu g;
    if (!g.start() || fsr_skips(*g.dev)) return;
    rn::Renderer renderer(*g.dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::AaScene scene;
    JAGE_CHECK(rn::build_aa_scene(renderer, world, rn::AaSceneKind::Split, {}, 640, 180, scene, error));
    auto settings = rn::aa_scene_settings(640, 180);
    settings.upscaler = rn::UpscalerBackend::Fsr;
    settings.upscaler_mode = rn::UpscalerMode::Performance;
    settings.aa_method = rn::AaMethod::Temporal;
    std::vector<float> pixels;
    for (std::uint32_t f = 1; f <= 3; ++f) {
        rn::step_aa_scene(world, scene, f);
        JAGE_CHECK(renderer.render_to_float(world, settings, pixels, error));
        const auto& status = renderer.upscaler_status();
        JAGE_CHECK(renderer.stats().cameras == 2);
        JAGE_CHECK(status.active == rn::UpscalerBackend::Fsr && status.display_width == 320 && status.render_width == 160);
        JAGE_CHECK(status.reset == (f == 1) && status.resets == 1 && renderer.stats().jitter_phase == f - 1);
    }
}

// The first frame already names a kernel that did not build.
JAGE_TEST(upscaler_gpu, a_kernel_that_does_not_build_is_named_from_the_first_frame_on) {
    Gpu g;
    if (!g.start() || fsr_skips(*g.dev)) return;
    const jage::test::TempDir empty("no-shader-dependencies");
    std::string saved;
    const bool had_env = jage::platform::get_env("JAGE_SHADER_DEPENDENCIES", saved);
    JAGE_CHECK(jage::platform::set_env("JAGE_SHADER_DEPENDENCIES", empty.path()));
    rn::Renderer renderer(*g.dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::AaScene scene;
    JAGE_CHECK(rn::build_aa_scene(renderer, world, rn::AaSceneKind::Edge, {}, 128, 72, scene, error));
    auto settings = rn::aa_scene_settings(128, 72);
    settings.upscaler = rn::UpscalerBackend::Fsr;
    std::vector<float> pixels;
    for (int f = 0; f < 2; ++f) {
        JAGE_CHECK(renderer.render_to_float(world, settings, pixels, error));
        const auto& status = renderer.upscaler_status();
        std::printf("    frame %d: %s\n", f + 1, status.reason.substr(0, 90).c_str());
        JAGE_CHECK(status.active == rn::UpscalerBackend::None && status.reason.find("did not build") != std::string::npos);
    }
    JAGE_CHECK(had_env ? jage::platform::set_env("JAGE_SHADER_DEPENDENCIES", saved) : jage::platform::unset_env("JAGE_SHADER_DEPENDENCIES"));
}

JAGE_TEST(upscaler_gpu, vulkan_core_census_holds_the_phone_kernel_even_without_a_tier_request) {
    r::DeviceDesc desc;
    desc.target_limits = r::TargetLimits::VulkanCore;
    Gpu g;
    g.dev = jage::test::try_create_native_device(desc);
    if (!jage::test::require_graphics_device(g.dev, "upscaler census") || fsr_skips(*g.dev)) return;
    bool prepare = false, sharpen = false;
    for (const auto& req : rn::upscaler_census(*g.dev)) {
        if (req.entry == "csPrepareInputs") {
            prepare = true;
            for (const auto& define : req.defines) JAGE_CHECK(!define.starts_with("FSR3_DEVICE_SCOPE_ATOMICS"));
        }
        if (req.entry == "csRcas") sharpen = true;
    }
    JAGE_CHECK(prepare && sharpen);
}

JAGE_TEST(upscaler_gpu, the_xess_failure_path_writes_every_output_pixel) {
    Gpu g;
    if (!g.start() || fsr_skips(*g.dev)) return;
    auto& dev = *g.dev;
    rn::Renderer::Shader kernel;
    std::string error;
    if (!rn::build_shader(dev, "upscaler_xess_inputs.slang", "csFallback", r::ShaderStage::Compute, kernel, error)) {
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    r::ComputePipelineDesc cd;
    cd.compute = kernel.object.get();
    cd.name = "xess-fallback-test";
    const auto pipe = dev.create_compute_pipeline(cd);
    JAGE_CHECK(pipe.valid());
    if (!pipe.valid()) return;
    constexpr std::uint32_t w = 17, h = 9;
    const auto pitch = r::texture_copy_pitch(w * 8);
    dev.begin_frame();
    r::TextureDesc td;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.upload_state = r::ResourceState::ShaderRead;
    const std::uint8_t red[] = {255, 0, 0, 255};
    const auto source = dev.create_texture(td, red);
    td.width = w; td.height = h;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::Storage | r::TextureUsage::CopySource;
    const auto out = dev.create_texture(td);
    const auto sampler = dev.create_sampler(r::SamplerDesc{});
    r::BufferDesc rb;
    rb.size = pitch * h;
    rb.usage = r::BufferUsage::CopyDest;
    rb.memory = r::MemoryKind::Readback;
    const auto back = dev.create_buffer(rb);
    auto* list = dev.create_command_list(r::QueueType::Graphics, "xess-fallback");
    list->begin();
    const r::TextureBarrier write[] = {{out, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
    list->barrier(write, {});
    const r::TextureHandle inputs[] = {source};
    list->use_resources(inputs, {});
    list->begin_compute_pass(r::ComputePassDesc{});
    rn::xess_fallback(dev, *list, pipe, kernel.slot("gFallback"), source, out, dev.bindless_index(sampler), w, h);
    list->end_compute_pass();
    const r::TextureBarrier copy[] = {{out, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    list->barrier(copy, {});
    list->copy_texture_to_buffer(out, r::TextureRegion{}, back, 0, pitch);
    list->end();
    r::CommandList* lists[] = {list};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    const auto* data = static_cast<const std::uint16_t*>(dev.map(back));
    std::size_t written = 0;
    for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
        const auto* px = data + y * (pitch / 2) + x * 4;
        if (px[0] == 0x3c00 && px[1] == 0 && px[2] == 0 && px[3] == 0x3c00) ++written;
    }
    JAGE_CHECK(written == w * h);
    dev.unmap(back);
    dev.destroy_command_list(list);
    dev.destroy(pipe); dev.destroy(back); dev.destroy(source); dev.destroy(out); dev.destroy(sampler);
    dev.end_frame();
}

JAGE_TEST(upscaler_gpu, the_comparison_includes_temporal_at_the_same_scale) {
    if (!jage::test::require_native_backend("the upscaler comparison")) return;
    const jage::test::TempDir out("upscaler-comparison");
    const std::string dir = out.path();
    JAGE_CHECK(rn::cmd_render_upscaler(std::array<std::string_view, 14>{"upscaler", "--backend", "fsr", "--scene", "edge", "--size", "320x180",
                                                                    "--scale", "0.5", "--frames", "3", "--out", dir, "--json"}) == 0);
    JAGE_CHECK(jage::platform::exists(jage::platform::join(dir, "edge-320x180-fsr-scale-0.500000-temporal.png")));
}

JAGE_TEST(upscaler_gpu, a_camera_cut_resets_the_history) {
    Gpu g;
    if (!g.start()) return;
    if (fsr_skips(*g.dev)) return;
    rn::UpscalerRun run;
    run.frames = 12;
    run.cut = 7;
    run.scale = 0.77f;
    rn::UpscalerMeasure m;
    std::string error;
    JAGE_CHECK(rn::measure_upscaler_scene(*g.dev, run, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    std::printf("    fsr %ux%u to %ux%u, resets on frames", m.status.render_width, m.status.render_height, m.status.display_width, m.status.display_height);
    for (const std::uint32_t f : m.reset_frames) std::printf(" %u", f);
    std::printf(", E %.3f, bicubic %.3f, native %.3f\n", m.e, m.e_bicubic, m.e_native);
    JAGE_CHECK(m.status.active == rn::UpscalerBackend::Fsr);
    JAGE_CHECK((m.reset_frames == std::vector<std::uint32_t>{1, 7}));
    JAGE_CHECK(m.status.resets == 2);
    JAGE_CHECK(m.status.reference_scale && m.status.render_width == 246 && m.status.render_height == 139);
    JAGE_CHECK(m.native.size() == 320u * 180u * 4u && m.native.size() == m.frame.size() && m.native != m.bicubic);
}

// Compare the sixteenth frame with bicubic and the backend reference.
JAGE_TEST(upscaler_gpu, fsr_upscales_a_scaled_frame_against_its_reference) {
    Gpu g;
    if (!g.start()) return;
    if (fsr_skips(*g.dev)) return;
    rn::UpscalerRun run;
    run.frames = 16;
    rn::UpscalerMeasure m;
    std::string error;
    JAGE_CHECK(rn::measure_upscaler_scene(*g.dev, run, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    std::printf("    fsr E %.3f, bicubic %.3f, native %.3f levels; mean SSIM %.4f, bicubic %.4f\n", m.e, m.e_bicubic, m.e_native, m.mssim, m.mssim_bicubic);
    JAGE_CHECK(m.status.active == rn::UpscalerBackend::Fsr);
    if (m.status.active != rn::UpscalerBackend::Fsr) return;
    JAGE_CHECK(m.mssim > m.mssim_bicubic);
    const r::Backend backend = g.dev->capabilities().backend;
    const std::string file = std::string(JAGE_RENDERER_REFS) + "/" + rn::upscaler_reference_name(rn::UpscalerBackend::Fsr, backend);
    const std::vector<std::uint8_t> frame = rn::aa_reference_bytes(m.frame);
    std::vector<std::uint8_t> ref;
    if (jage::test::load_reference(file, frame, ref, rn::owns_reference(backend))) {
        const jage::test::ReferenceAdapter adapter = jage::test::reference_adapter(g.dev->capabilities());
        const jage::test::ReferenceDifference d = jage::test::compare_with_reference(frame, ref, 4, adapter);
        std::printf("    against %s: %zu bytes beyond four levels, %zu pixels beyond eight, %zu beyond 32\n", file.c_str(), d.bytes, d.pixels, d.beyond);
        JAGE_CHECK(upscaled_frame_holds(d, adapter, frame.size()));
        if (!upscaled_frame_holds(d, adapter, frame.size())) jage::test::keep_actual(file, frame);
    }
}

// Bug: the upscalers took plain TAA's 64 jitter phases, so ultra performance (3.0x) ran fewer than its 72.
JAGE_TEST(upscaler_gpu, ultra_performance_jitters_over_72_phases) {
    Gpu g;
    if (!g.start() || fsr_skips(*g.dev)) return;
    rn::UpscalerRun run;
    run.mode = rn::UpscalerMode::UltraPerformance;
    run.width = 330;
    run.frames = 2;
    rn::UpscalerMeasure m;
    std::string error;
    JAGE_CHECK(rn::measure_upscaler_scene(*g.dev, run, m, error));
    std::printf("    fsr ultra performance %ux%u from %ux%u: %u jitter phases%s\n", m.status.display_width, m.status.display_height, m.status.render_width, m.status.render_height,
                m.status.jitter_phases, error.c_str());
    JAGE_CHECK(m.status.active == rn::UpscalerBackend::Fsr && m.status.render_width == 110 && m.status.jitter_phases == 72);
}

// XeSS on a D3D12 device that runs it, with its own reference; elsewhere the chain's reason.
JAGE_TEST(upscaler_gpu, xess_upscales_where_it_runs_and_names_its_reason_elsewhere) {
    Gpu g;
    if (!g.start()) return;
    std::string reason;
    const rn::UpscalerBackend runs = rn::resolve_upscaler(g.dev->capabilities(), rn::UpscalerBackend::Xess, reason);
    if (runs != rn::UpscalerBackend::Xess) {
        std::printf("    xess: %s\n", reason.c_str());
        JAGE_CHECK(!reason.empty());
        return;
    }
    rn::UpscalerRun run;
    run.backend = rn::UpscalerBackend::Xess;
    run.frames = 16;
    rn::UpscalerMeasure m;
    std::string error;
    JAGE_CHECK(rn::measure_upscaler_scene(*g.dev, run, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    std::printf("    xess %s: E %.3f, bicubic %.3f; mean SSIM %.4f, bicubic %.4f%s%s\n", std::string(rn::upscaler_name(m.status.active)).c_str(), m.e, m.e_bicubic, m.mssim, m.mssim_bicubic,
                m.status.reason.empty() ? "" : "; ", m.status.reason.c_str());
    if (m.status.active != rn::UpscalerBackend::Xess) { JAGE_CHECK(!m.status.reason.empty()); return; }
    std::printf("    xess: %u of the first %u frames recorded on a thread other than its context's creator\n", m.status.calls_elsewhere, run.frames - 1);
    JAGE_CHECK(m.mssim > m.mssim_bicubic);
    const r::Capabilities& caps = g.dev->capabilities();
    if (jage::test::reference_adapter(caps) == jage::test::ReferenceAdapter::Hardware && caps.vendor_id == kIntelVendor) {
        std::printf("    xess: an Intel adapter runs XeSS's Intel model (XMX on Arc), which WARP's DP4a file does not describe: not compared\n");
        return;
    }
    const std::string file = std::string(JAGE_RENDERER_REFS) + "/" + rn::upscaler_reference_name(rn::UpscalerBackend::Xess, g.dev->capabilities().backend);
    const std::vector<std::uint8_t> frame = rn::aa_reference_bytes(m.frame);
    std::vector<std::uint8_t> ref;
    if (jage::test::load_reference(file, frame, ref, rn::owns_reference(g.dev->capabilities().backend))) {
        const jage::test::ReferenceAdapter adapter = jage::test::reference_adapter(g.dev->capabilities());
        const jage::test::ReferenceDifference d = jage::test::compare_with_reference(frame, ref, 4, adapter);
        std::printf("    against %s: %zu bytes beyond four levels, %zu pixels beyond eight, %zu beyond 32\n", file.c_str(), d.bytes, d.pixels, d.beyond);
        JAGE_CHECK(upscaled_frame_holds(d, adapter, frame.size()));
        if (!upscaled_frame_holds(d, adapter, frame.size())) jage::test::keep_actual(file, frame);
    }
}
