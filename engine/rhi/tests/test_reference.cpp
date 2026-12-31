#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/profiler.hpp"

#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "common/rhi_commands_internal.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/gpu.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/start.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "../src/common/device_base.hpp"
#include "../src/common/gpu_failure_log.hpp"
#include "../src/common/gpu_hang_guard.hpp"
#include "../src/d3d12/d3d12_runtime.hpp"
#include "common/device_base.hpp"
#include "flat_shader.hpp"
#include "forwarding_device.hpp"
#if defined(__APPLE__)
#include "../src/metal/metal_faults.hpp"

extern "C" {
void* jage_test_metal_layer(void);
void jage_test_release_metal_layer(void* layer);
}
#endif
#include "block_upload.hpp"
#if defined(JAGE_RHI_VULKAN)
#include "../src/vulkan/device_vulkan.hpp"
#include "../src/vulkan/vulkan_faults.hpp"
#endif
#if defined(_WIN32)
#include "../src/d3d12/d3d12_faults.hpp"
#endif
#if !defined(_WIN32)
#include <sys/stat.h>
#endif
#if defined(__APPLE__)
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include "../src/metal/metal_cache.hpp"
#include "../src/metal/metal_faults.hpp"
#endif

namespace r = jage::rhi;
namespace p = jage::platform;

namespace {
// The device the suites test: the build's native one, or on a build with the Vulkan device that one, which is not native (manual 08, "Vulkan");
// under a forced GL class the OpenGL ES device.
r::DeviceDesc suite_desc() {
    r::DeviceDesc dd;
    if (jage::test::forced_gles_class() != r::DeviceClass::None) {
        dd.backend = r::Backend::Gles;
        dd.prefer_native = false;
        dd.validation = true;
        return dd;
    }
#if defined(JAGE_RHI_VULKAN)
    dd.backend = r::Backend::Vulkan;
    dd.prefer_native = false;
    dd.validation = true;  // each suite ends with no_vulkan_validation_message
#endif
    return dd;
}
// The suite's process saw no message of the Vulkan validation layer; the last test of each suite that runs on the device.
void no_vulkan_validation_message() {
#if defined(JAGE_RHI_VULKAN)
    const std::uint64_t n = r::vulkan_validation_messages_in_process();
    std::printf("    vulkan validation messages in this suite: %llu\n", static_cast<unsigned long long>(n));
    JAGE_CHECK(n == 0);
#else
    std::printf("    no Vulkan backend in this build: skipped\n");
#endif
}
}  // namespace

// Every case on the native backend (validation on) against the stored reference; raster cases skip without a device.
JAGE_TEST(reference, the_empty_indirect_bench_times_both_passes) {
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "the empty indirect benchmark");
    if (!dev) return;
    if (!dev->capabilities().timestamps) { std::printf("    backend %s has no timestamps: skipped\n", std::string(r::backend_name(dev->capabilities().backend)).c_str()); return; }
    r::EmptyIndirectBench spec;
    spec.draws = 16;
    spec.frames = 3;
    spec.width = spec.height = 64;
    r::EmptyIndirectResult res;
    std::string error;
    const bool ran = r::bench_empty_indirect(*dev, spec, res, error);
    if (!ran) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ran && res.frames == 2 && res.empty_gpu_ms >= 0 && res.draws_gpu_ms >= 0 && res.record_us >= 0);
}

JAGE_TEST(reference, native_backend_matches_stored_images) {
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    const bool raster = dev->capabilities().backend != r::Backend::Null;
    if (!raster) (void)jage::test::require_graphics_device(false, "raster reference cases");
    std::string dir;
    JAGE_CHECK(p::get_env("JAGE_RHI_REFERENCE_DIR", dir));
    for (const r::ReferenceCase& c : r::reference_cases()) {
        if (c.needs_raster && !raster) continue;
        if (c.compute && !dev->capabilities().compute) { std::printf("    %s: the device class runs no compute, skipped\n", std::string(c.name).c_str()); continue; }
        std::vector<std::uint8_t> out, ref;
        std::string error;
        const bool rendered = r::render_reference(*dev, c, out, error);
        if (!rendered) std::printf("    %s: %s\n", std::string(c.name).c_str(), error.c_str());
        JAGE_CHECK(rendered);
        const std::string file = p::join(dir, std::string(c.name) + (c.compute ? ".bin" : ".rgba"));
        if (!jage::test::load_reference(file, out, ref, dev->capabilities().backend == r::Backend::Metal)) continue;
        const std::size_t diff = r::compare_reference(out, ref, 1);
        if (diff != 0) { std::printf("    %s: %zu bytes differ\n", std::string(c.name).c_str(), diff); jage::test::keep_actual(file, out); }
        JAGE_CHECK(diff == 0);
    }
    // The low profile: every case through the constant-buffer handle table, then the textured case in window 1.
    if (raster) {
        struct Run { const char* label; r::ReferenceOptions options; const char* only; };
        const Run runs[] = {{"low", {"low", 0}, nullptr}, {"low window 1", {"low", 1}, "textured"}, {"storage window 1", {"", 1}, "textured"}};
        for (const Run& run : runs) {
            // the low profile's constant-buffer table is not a Vulkan path (manual 08, "Vulkan descriptors") and not a GL one, which binds texture slots
            if (run.options.profile == "low" && dev->capabilities().backend == r::Backend::Vulkan) { std::printf("    %s: not a Vulkan path, skipped\n", run.label); continue; }
            if (run.options.profile == "low" && dev->capabilities().backend == r::Backend::Gles) { std::printf("    %s: not a GL path (texture slots), skipped\n", run.label); continue; }
            for (const r::ReferenceCase& c : r::reference_cases()) {
                if (!c.needs_raster || (run.only != nullptr && c.name != run.only)) continue;
                std::vector<std::uint8_t> out, ref;
                std::string error;
                const bool rendered = r::render_reference(*dev, c, out, error, run.options);
                if (!rendered) std::printf("    %s %s: %s\n", run.label, std::string(c.name).c_str(), error.c_str());
                JAGE_CHECK(rendered);
                JAGE_CHECK(jage::test::read_reference(p::join(dir, std::string(c.name) + (c.compute ? ".bin" : ".rgba")), ref));
                const std::size_t diff = r::compare_reference(out, ref, 1);
                if (diff != 0) std::printf("    %s %s: %zu bytes differ\n", run.label, std::string(c.name).c_str(), diff);
                JAGE_CHECK(diff == 0);
            }
        }
    }
    // the second run of a pipeline is a cache hit
    if (raster) {
        std::vector<std::uint8_t> out;
        std::string error;
        JAGE_CHECK(r::render_reference(*dev, r::reference_cases()[1], out, error));
        JAGE_CHECK(dev->frame_stats().pipeline_misses == 0);
    }
    dev->pipeline_cache_flush();
}

// Validated Metal devices skip MTLBinaryArchive so an evicted archive directory never triggers a multi-second MTLGPUDebug recompilation.
JAGE_TEST(reference, shader_validation_skips_metal_binary_archive_and_avoids_recompilation) {
    if (!jage::test::require_native_backend("Metal shader validation pipeline cache", suite_desc().backend)) return;
    std::string val_env;
    if (!p::get_env("MTL_SHADER_VALIDATION", val_env) || val_env != "1") { std::printf("    MTL_SHADER_VALIDATION is not 1: skipped\n"); return; }
    const jage::test::TempDir warm_tmp("val-archive-warm", false);
    r::DeviceDesc dd = suite_desc();
    dd.pipeline_cache_directory = warm_tmp.path();
    std::unique_ptr<r::Device> probe = r::create_device(dd);
    JAGE_CHECK(probe != nullptr);
    if (!probe || probe->capabilities().backend != r::Backend::Metal) { std::printf("    not Metal: skipped\n"); return; }
    const std::string lib = jage::shaders::engine_library_path();
    const std::string rhi_dir = p::join(lib, "rhi");
    const std::string ren_dir = p::join(lib, "renderer");
    const auto compile_stage = [&](const char* entry, jage::shaders::Stage stage, jage::shaders::CompileResult& out, std::vector<r::ShaderBinding>& bindings) {
        jage::shaders::CompileRequest req;
        req.source_path = p::join(ren_dir, "lit.slang");
        req.search_paths = {rhi_dir, ren_dir};
        req.entry = entry;
        req.stage = stage;
        req.target = r::shader_target(*probe);
        out = jage::shaders::compile(req);
        if (!out.ok) return false;
        bindings.clear();
        for (const jage::shaders::Binding& b : out.bindings) {
            r::BindingKind kind = r::BindingKind::StorageBuffer;
            if (b.kind == jage::shaders::BindingKind::ConstantBuffer) kind = r::BindingKind::ConstantBuffer;
            else if (b.kind == jage::shaders::BindingKind::PushConstant) kind = r::BindingKind::PushConstants;
            else if (b.kind == jage::shaders::BindingKind::Texture) kind = r::BindingKind::Texture;
            else if (b.kind == jage::shaders::BindingKind::Sampler) kind = r::BindingKind::Sampler;
            else if (b.kind == jage::shaders::BindingKind::StorageTexture) kind = r::BindingKind::StorageTexture;
            bindings.push_back(r::ShaderBinding{b.name, kind, b.set, b.slot, b.size, b.writable, b.texture});
        }
        return true;
    };
    jage::shaders::CompileResult vs_res, fs_res;
    std::vector<r::ShaderBinding> vs_bind, fs_bind;
    JAGE_CHECK(compile_stage("vsLit<3158144>", jage::shaders::Stage::Vertex, vs_res, vs_bind));
    JAGE_CHECK(compile_stage("fsLit<3158144>", jage::shaders::Stage::Fragment, fs_res, fs_bind));
    if (!vs_res.ok || !fs_res.ok) return;
    constexpr r::VertexAttribute kAttrs[] = {
        {0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float3, 12, 0, "NORMAL", 0}, {2, r::VertexFormat::Float4, 24, 0, "TANGENT", 0},
        {3, r::VertexFormat::Float2, 40, 0, "TEXCOORD", 0}, {4, r::VertexFormat::Float2, 48, 0, "TEXCOORD", 1}, {5, r::VertexFormat::UByte4Norm, 56, 0, "COLOR", 0}};
    constexpr r::VertexBufferLayout kBufs[] = {{64, false, false}};
    auto make_pipeline = [&](r::Device& dev, std::uint32_t& misses, std::uint32_t& lookups, double& ms) {
        r::ShaderDesc vsd;
        vsd.stage = r::ShaderStage::Vertex;
        vsd.code = vs_res.code;
        vsd.entry = jage::shaders::entry_function_name("vsLit<3158144>");
        vsd.bindings = vs_bind;
        vsd.code_hash = vs_res.key;
        vsd.name = "val-archive-vs";
        r::ShaderDesc fsd;
        fsd.stage = r::ShaderStage::Fragment;
        fsd.code = fs_res.code;
        fsd.entry = jage::shaders::entry_function_name("fsLit<3158144>");
        fsd.bindings = fs_bind;
        fsd.code_hash = fs_res.key;
        fsd.name = "val-archive-fs";
        std::unique_ptr<r::ShaderObject> vs = dev.create_shader(vsd);
        std::unique_ptr<r::ShaderObject> fs = dev.create_shader(fsd);
        if (!vs || !fs) return false;
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.attributes = kAttrs;
        pd.vertex_buffers = kBufs;
        pd.color_formats[0] = r::Format::RGBA16Float;
        pd.color_count = 1;
        pd.depth_format = r::Format::D32Float;
        pd.samples = 1;
        pd.name = "val-archive-lit";
        const std::int64_t t0 = p::monotonic_ns();
        const r::PipelineHandle pipe = dev.create_graphics_pipeline(pd);
        ms = static_cast<double>(p::monotonic_ns() - t0) / 1e6;
        misses = dev.frame_stats().pipeline_misses;
        lookups = dev.frame_stats().pipeline_archive_lookups;
        if (pipe.valid()) dev.destroy(pipe);
        return pipe.valid();
    };
    std::uint32_t warm_misses = 0, warm_lookups = 0, cold_misses = 0, cold_lookups = 0;
    double warm_ms = 0, cold_ms = 0;
    JAGE_CHECK(make_pipeline(*probe, warm_misses, warm_lookups, warm_ms));
    probe.reset();
    bool wrote_archive = false;
    const auto measure_empty_cache = [&]() -> double {
        const jage::test::TempDir cold_tmp("val-archive-cold", false);
        dd.pipeline_cache_directory = cold_tmp.path();
        std::unique_ptr<r::Device> second = r::create_device(dd);
        JAGE_CHECK(second != nullptr);
        if (!second) return 0.0;
        double ms = 0;
        JAGE_CHECK(make_pipeline(*second, cold_misses, cold_lookups, ms));
        const std::string stored_dir = second->pipeline_cache_directory();
        second.reset();
        wrote_archive = false;
        std::vector<p::FileInfo> files;
        if (p::list_directory(stored_dir, files)) {
            for (const p::FileInfo& f : files) {
                if (f.name.starts_with("pipelines-") && f.name.ends_with(".metallib")) wrote_archive = true;
            }
        }
        (void)p::remove_directory(cold_tmp.path());
        cold_ms = ms;
        return ms;
    };
    (void)jage::test::timing_bound("rhi.reference validated lit pipeline on empty cache dir", jage::test::Bound::AtMost, 2000.0, "ms", measure_empty_cache);
    std::printf("    validated lit pipeline on empty cache dir: %.1f ms (warm %.1f ms), misses=%u, lookups=%u, wrote_archive=%d\n",
                cold_ms, warm_ms, cold_misses, cold_lookups, wrote_archive ? 1 : 0);
    JAGE_CHECK(cold_misses == 0 && cold_lookups == 0 && !wrote_archive);
    (void)p::remove_directory(warm_tmp.path());
}

namespace {
// Clears a 16-bit float target between two halves and reads it back; the texel or false when the readback did not map.
bool half_clear(r::Device& dev, std::uint16_t (&texel)[4]) {
    r::TextureDesc td;
    td.width = td.height = 4;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "half-clear";
    const r::TextureHandle target = dev.create_texture(td);
    const std::uint32_t pitch = r::texture_copy_pitch(4 * 8);
    r::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(pitch) * 4;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "half-clear-readback";
    const r::BufferHandle readback = dev.create_buffer(rb);
    dev.begin_frame();
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "half-clear");
    cl->begin();
    const r::TextureBarrier to_target[] = {{target, r::ResourceState::Common, r::ResourceState::RenderTarget}};
    cl->barrier(to_target, {});
    r::RenderPassDesc rp;
    rp.name = "half-clear";
    rp.color_count = 1;
    rp.colors[0].texture = target;
    // sRGB 0.5, 0.6 and 0.7 made linear: green and blue lie above the midpoint between their two nearest halves
    const float clear[4] = {0.21404114f, 0.31854677f, 0.44798842f, 1.0f};
    std::memcpy(rp.colors[0].clear, clear, sizeof clear);
    cl->begin_render_pass(rp);
    cl->end_render_pass();
    const r::TextureBarrier to_copy[] = {{target, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
    cl->barrier(to_copy, {});
    r::TextureRegion all;
    cl->copy_texture_to_buffer(target, all, readback, 0, pitch);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    const void* p = dev.map(readback);
    if (p != nullptr) std::memcpy(texel, p, sizeof texel);
    dev.unmap(readback);
    dev.end_frame();
    dev.wait_idle();
    dev.destroy_command_list(cl);
    dev.destroy(readback);
    dev.destroy(target);
    std::printf("    cleared to %04x %04x %04x %04x\n", texel[0], texel[1], texel[2], texel[3]);
    return p != nullptr;
}
bool nearest_halves(const std::uint16_t (&texel)[4]) { return texel[0] == 0x32D9 && texel[1] == 0x3519 && texel[2] == 0x372B && texel[3] == 0x3C00; }
}  // namespace

// The terrain's face patch hands each triangle's plane to its pixels from the triangle's first vertex; OpenGL ES's provoking vertex is the last
JAGE_TEST(reference, a_flat_value_comes_from_the_first_vertex) {
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    if (dev->capabilities().backend == r::Backend::Null) { (void)jage::test::require_graphics_device(false, "this case's rendering"); return; }
    std::uint32_t vertex = 3;
    std::string error;
    const bool ok = r::flat_vertex(*dev, vertex, error);
    std::printf("    flat values from vertex %u%s%s\n", vertex, error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(ok && vertex == (dev->capabilities().backend == r::Backend::Gles ? 2u : 0u));
    if (dev->capabilities().backend == r::Backend::Metal) {
        JAGE_CHECK(!dev->capabilities().mesh_shaders || dev->capabilities().shader_barycentrics);
        JAGE_CHECK(jage::shaders::metal_barycentrics() == dev->capabilities().shader_barycentrics);
    }
}

// A 16-bit float target cleared between two halves stores the nearest one, as Metal does: D3D12 under WARP truncated it.
namespace {
// Gradients, hard edges and noise in 64x40: no ASTC footprint divides 40, so the bottom blocks are partial.
jage::assets::Image astc_source(bool srgb) {
    jage::assets::Image img;
    img.width = 64; img.height = 40; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = srgb;
    img.pixels.resize(64 * 40 * 4);
    std::uint32_t noise = 0x9E3779B9u;
    for (std::uint32_t y = 0; y < 40; ++y) for (std::uint32_t x = 0; x < 64; ++x) {
        noise = noise * 1664525u + 1013904223u;
        std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(y) * 64 + x) * 4;
        px[0] = static_cast<std::uint8_t>(x * 4);
        px[1] = static_cast<std::uint8_t>(y * 6 + ((x / 9 + y / 7) % 2 ? 40 : 0));
        px[2] = static_cast<std::uint8_t>(x < 32 ? 30 + (noise >> 27) : 220 - (noise >> 26));
        px[3] = static_cast<std::uint8_t>(x * 2 + 120);
    }
    return img;
}
}  // namespace

// Every ASTC format the device samples: JAGE's software decoder and the GPU agree texel for texel (the sRGB ones after the
// sampler's conversion), and Metal's decode matches its stored image; uploads and readbacks of partial blocks at every mip.
JAGE_TEST(reference, astc_decodes_on_the_gpu_as_the_software_decoder_does) {
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(suite_desc(), "ASTC GPU decode");
    if (dev == nullptr) return;
    const r::Backend backend = dev->capabilities().backend;
    const r::Format formats[] = {r::Format::ASTC4x4Unorm, r::Format::ASTC4x4Srgb, r::Format::ASTC5x5Unorm, r::Format::ASTC5x5Srgb, r::Format::ASTC6x6Unorm, r::Format::ASTC6x6Srgb, r::Format::ASTC8x8Unorm, r::Format::ASTC8x8Srgb};
    std::string error;
    if (backend == r::Backend::D3D12) {
        for (const r::Format f : formats) JAGE_CHECK(!dev->supports_format(f, r::TextureUsage::Sampled));
        std::printf("    Direct3D 12 samples no ASTC: the capability query says so\n");
    }
    // D3D12 takes a BC texture whose top level is whole blocks only; its lower levels still end in partial blocks
    const bool whole_top = backend == r::Backend::D3D12;
    if (dev->supports_format(r::Format::BC7Unorm, r::TextureUsage::Sampled)) JAGE_CHECK(r::testing::block_upload_round_trips(*dev, r::Format::BC7Unorm, whole_top ? 28 : 29, whole_top ? 12 : 13, error));
    std::string dir;
    JAGE_CHECK(p::get_env("JAGE_RHI_REFERENCE_DIR", dir));
    for (const r::Format f : formats) {
        const std::string name(r::format_name(f));
        if (!dev->supports_format(f, r::TextureUsage::Sampled)) { std::printf("    %s: not sampled by this device, skipped\n", name.c_str()); continue; }
        if (backend == r::Backend::Gles) std::printf("    %s: OpenGL ES reads no compressed blocks back, the round trip of the blocks skipped\n", name.c_str());
        else JAGE_CHECK(r::testing::block_upload_round_trips(*dev, f, 29, 13, error));
        if (!jage::assets::astc_encoder_available()) { std::printf("    %s: a build without the ASTC encoder, decode skipped\n", name.c_str()); continue; }
        const bool srgb = name.ends_with("-srgb");
        const jage::assets::Image src = astc_source(srgb);
        std::vector<std::uint8_t> blocks;
        jage::assets::Image soft;
        JAGE_CHECK(jage::assets::encode_texture(src, jage::assets::TextureRole::Color, f, 0, blocks, error) && jage::assets::decode_texture(f, 64, 40, blocks, soft, error));
        if (soft.pixels.size() != src.pixels.size()) continue;
        r::TextureDesc td;
        td.width = 64; td.height = 40;
        td.format = f;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
        td.name = "astc-decode";
        const r::TextureHandle tex = dev->create_texture(td, blocks);
        std::vector<std::uint8_t> out;
        const bool rendered = r::render_texture_texels(*dev, tex, 64, 40, out, error);
        if (!rendered) std::printf("    %s: %s\n", name.c_str(), error.c_str());
        JAGE_CHECK(rendered && out.size() == soft.pixels.size());
        dev->destroy(tex);
        if (!rendered || out.size() != soft.pixels.size()) continue;
        // the sampler returns linear values for an sRGB format; the target stores them as they are
        int worst = 0;
        for (std::size_t i = 0; i < out.size(); ++i) {
            int want = soft.pixels[i];
            if (srgb && i % 4 != 3) want = static_cast<int>(std::lround(jage::assets::srgb_to_linear(static_cast<float>(soft.pixels[i]) / 255.0f) * 255.0f));
            worst = std::max(worst, std::abs(static_cast<int>(out[i]) - want));
        }
        std::printf("    %s: GPU against the software decoder, largest difference %d\n", name.c_str(), worst);
        JAGE_CHECK(worst <= 1);  // one level: the GPU rounds its fp16 or sRGB decode to 8 bits
        const std::string file = p::join(dir, name + ".rgba");
        if (backend != r::Backend::Metal) continue;
        std::vector<std::uint8_t> ref;
        if (!jage::test::load_reference(file, out, ref, true)) continue;
        const std::size_t diff = r::compare_reference(out, ref, 1);  // another Apple GPU may round the last bit as the software comparison allows
        if (diff != 0) { std::printf("    %s: %zu bytes differ from %s\n", name.c_str(), diff, file.c_str()); jage::test::keep_actual(file, out); }
        JAGE_CHECK(diff == 0);
    }
}

// Every ETC2 and EAC format the device samples: JAGE's own software decoder and the GPU agree texel for texel (within 1 level), and Metal's decode matches its stored image.
JAGE_TEST(reference, etc2_decodes_on_the_gpu_as_the_software_decoder_does) {
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(suite_desc(), "ETC2/EAC GPU decode");
    if (dev == nullptr) return;
    const r::Backend backend = dev->capabilities().backend;
    const r::Format formats[] = {r::Format::Etc2Rgb8Srgb, r::Format::Etc2Rgb8Unorm, r::Format::Etc2Rgba8Srgb, r::Format::Etc2Rgba8Unorm, r::Format::EacR11Unorm, r::Format::EacRg11Unorm};
    std::string error;
    if (backend == r::Backend::D3D12) {
        for (const r::Format f : formats) JAGE_CHECK(!dev->supports_format(f, r::TextureUsage::Sampled));
        std::printf("    Direct3D 12 samples no ETC2 or EAC: the capability query says so\n");
    }
    std::string dir;
    JAGE_CHECK(p::get_env("JAGE_RHI_REFERENCE_DIR", dir));
    for (const r::Format f : formats) {
        const std::string name(r::format_name(f));
        if (!dev->supports_format(f, r::TextureUsage::Sampled)) { std::printf("    %s: not sampled by this device, skipped\n", name.c_str()); continue; }
        if (backend == r::Backend::Gles) std::printf("    %s: OpenGL ES reads no compressed blocks back, the round trip of the blocks skipped\n", name.c_str());
        else JAGE_CHECK(r::testing::block_upload_round_trips(*dev, f, 29, 13, error));
        const bool srgb = r::format_is_srgb(f);
        const jage::assets::Image src = astc_source(srgb);
        std::vector<std::uint8_t> blocks;
        jage::assets::Image soft;
        JAGE_CHECK(jage::assets::encode_texture(src, jage::assets::TextureRole::Color, f, 1, blocks, error) && jage::assets::decode_texture(f, 64, 40, blocks, soft, error));
        if (soft.pixels.size() != src.pixels.size()) continue;
        r::TextureDesc td;
        td.width = 64; td.height = 40;
        td.format = f;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
        td.name = "etc2-decode";
        const r::TextureHandle tex = dev->create_texture(td, blocks);
        std::vector<std::uint8_t> out;
        const bool rendered = r::render_texture_texels(*dev, tex, 64, 40, out, error);
        if (!rendered) std::printf("    %s: %s\n", name.c_str(), error.c_str());
        JAGE_CHECK(rendered && out.size() == soft.pixels.size());
        dev->destroy(tex);
        if (!rendered || out.size() != soft.pixels.size()) continue;
        int worst = 0;
        for (std::size_t i = 0; i < out.size(); ++i) {
            int want = soft.pixels[i];
            if (srgb && i % 4 != 3) want = static_cast<int>(std::lround(jage::assets::srgb_to_linear(static_cast<float>(soft.pixels[i]) / 255.0f) * 255.0f));
            worst = std::max(worst, std::abs(static_cast<int>(out[i]) - want));
        }
        std::printf("    %s: GPU against the software decoder, largest difference %d\n", name.c_str(), worst);
        JAGE_CHECK(worst <= 1);
        const std::string file = p::join(dir, name + ".rgba");
        if (backend != r::Backend::Metal) continue;
        std::vector<std::uint8_t> ref;
        if (!jage::test::load_reference(file, out, ref, true)) continue;
        const std::size_t diff = r::compare_reference(out, ref, 1);
        if (diff != 0) { std::printf("    %s: %zu bytes differ from %s\n", name.c_str(), diff, file.c_str()); jage::test::keep_actual(file, out); }
        JAGE_CHECK(diff == 0);
    }
}

JAGE_TEST(reference, half_float_clears_store_the_nearest_half) {
    r::DeviceDesc dd = suite_desc();
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == r::Backend::Null) { (void)jage::test::require_graphics_device(false, "this case's rendering"); return; }
    std::uint16_t texel[4] = {};
    JAGE_CHECK(half_clear(*dev, texel) && nearest_halves(texel));
}

// Four pixels: 0 interior, 1 touched by the resolve here, 2 touched in the references, 3 interior.
JAGE_TEST(reference, msaa_comparison_pins_the_shading_and_the_pixels_the_resolve_leaves) {
    const std::vector<std::uint8_t> ref_one = {10, 10, 10, 255, 50, 50, 50, 255, 90, 90, 90, 255, 130, 130, 130, 255};
    std::vector<std::uint8_t> ref_msaa = ref_one, one = ref_one, msaa = ref_one;
    ref_msaa[8] = 70;  // pixel 2 resolved in the references
    msaa[4] = 30;      // pixel 1 resolved here
    std::size_t edges = 0;
    JAGE_CHECK(r::compare_msaa_reference(msaa, one, ref_msaa, ref_one, 4, &edges) == 0 && edges == 2);
    // a resolve that differs at a touched pixel is no difference: where it shades there is the GPU's
    msaa[4] = 45;
    msaa[8] = 99;
    JAGE_CHECK(r::compare_msaa_reference(msaa, one, ref_msaa, ref_one, 4) == 0);
    // an interior pixel that differs from the MSAA reference counts (the resolve or the shading broke)
    std::vector<std::uint8_t> bad = msaa;
    bad[12] = 120;
    bad[13] = 120;
    std::vector<std::uint8_t> bad_one = one;
    bad_one[12] = 120;
    bad_one[13] = 120;
    JAGE_CHECK(r::compare_msaa_reference(bad, bad_one, ref_msaa, ref_one, 4) == 4);  // in both images
    // the one-sample render pins the shading of every pixel, the touched ones included
    bad_one = one;
    bad_one[5] = 60;
    JAGE_CHECK(r::compare_msaa_reference(msaa, bad_one, ref_msaa, ref_one, 4) == 1);
    // a size mismatch is all bytes
    JAGE_CHECK(r::compare_msaa_reference(std::span(msaa).first(8), one, ref_msaa, ref_one, 4) == 16);
}

// A failed "two frames of one moment" check names the pixels that differ, their box, the worst delta and the first pixel's two values.
JAGE_TEST(reference, difference_text_names_where_two_images_differ) {
    std::vector<std::uint8_t> a(4 * 3 * 4, 7), b = a;  // 4 x 3 pixels
    JAGE_CHECK(r::describe_difference(a, b, 4).empty());
    b[(1 * 4 + 2) * 4 + 1] = 12;  // pixel (2, 1): green up by 5
    b[(2 * 4 + 3) * 4 + 0] = 1;   // pixel (3, 2): red down by 6
    const std::string text = r::describe_difference(a, b, 4);
    std::printf("    %s\n", text.c_str());
    JAGE_CHECK(text == "2 of 12 pixels differ (x 2 to 3, y 1 to 2), worst channel delta 6, first at (2, 1): 7 7 7 7 against 7 12 7 7");
    JAGE_CHECK(r::describe_difference(a, std::span(b).first(8), 4) == "the images differ in size: 48 and 8 values");
    // floats: the deltas keep their units and two NaN of any bits are no difference
    const float nan = std::numeric_limits<float>::quiet_NaN();
    std::vector<float> fa = {0.5f, 0.25f, nan, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f}, fb = fa;
    JAGE_CHECK(r::describe_difference(fa, fb, 2).empty());
    fb[4] = 1.5f;
    JAGE_CHECK(r::describe_difference(fa, fb, 2) == "1 of 2 pixels differ (x 1 to 1, y 0 to 0), worst channel delta 0.5, first at (1, 0): 1 1 1 1 against 1.5 1 1 1");
    // a NaN against a number is a difference of its own: counted by name, never a worst delta of 0 that hides it
    fb = fa;
    fb[2] = 0.125f;
    const std::string nan_text = r::describe_difference(fa, fb, 2);
    JAGE_CHECK(nan_text.find("1 of 2 pixels differ") == 0 && nan_text.find("1 values are NaN in one image only") != std::string::npos);
}

// The failure text of a probe: the differing frames, which of them a further frame equals, and where the frames were kept.
JAGE_TEST(reference, moment_difference_names_the_frames_and_keeps_them_when_the_folder_is_set) {
    const std::vector<std::uint8_t> first(2 * 2 * 4, 9);
    std::vector<std::uint8_t> second = first;
    second[5] = 200;
    std::string outer;  // CI sets the variable for the whole job: this test sets and restores its own
    const bool was_set = p::get_env("JAGE_PROBE_FAILURE_DIR", outer);
    JAGE_CHECK(p::unset_env("JAGE_PROBE_FAILURE_DIR"));
    const std::string plain = r::moment_difference(first, second, 2, &first, "probe");
    std::printf("    %s\n", plain.c_str());
    JAGE_CHECK(plain == "1 of 4 pixels differ (x 1 to 1, y 0 to 0), worst channel delta 191, first at (1, 0): 9 9 9 9 against 9 200 9 9; a further frame equals the first: yes, the second: no");
    const jage::test::TempDir dir_tmp_1("probe-frames", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(p::set_env("JAGE_PROBE_FAILURE_DIR", dir));
    const std::string kept = r::moment_difference(first, second, 2, nullptr, "probe");
    JAGE_CHECK(p::unset_env("JAGE_PROBE_FAILURE_DIR"));
    const std::string file_first = p::join(dir, "probe-first-2x2.rgba8"), file_second = p::join(dir, "probe-second-2x2.rgba8");
    JAGE_CHECK(kept == plain.substr(0, plain.find("; a further")) + "; frames kept: " + file_first + " " + file_second);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(file_second, bytes) && bytes == second);
    // floats keep their bytes, named by their own extension
    JAGE_CHECK(p::set_env("JAGE_PROBE_FAILURE_DIR", dir));
    const std::vector<float> ff(2 * 2 * 4, 0.25f);
    const std::string float_file = r::keep_probe_frame("floats", ff, 2);
    JAGE_CHECK(p::unset_env("JAGE_PROBE_FAILURE_DIR"));
    JAGE_CHECK(float_file == p::join(dir, "floats-2x2.rgba32f") && p::read_file(float_file, bytes) && bytes.size() == ff.size() * sizeof(float));
    JAGE_CHECK(r::keep_probe_frame("floats", ff, 2).empty());  // unset: nothing is written
    if (was_set) JAGE_CHECK(p::set_env("JAGE_PROBE_FAILURE_DIR", outer));
    (void)p::remove_directory(dir);
}

// A GPU restart fails every live command buffer: the first eight are described, the rest counted, and the buffers in flight are counted for wait_idle.
JAGE_TEST(reference, the_failure_log_describes_eight_failures_and_counts_the_rest) {
    jage::rhi::GpuFailureLog log;
    jage::rhi::CommandBufferFailure f;
    f.label = "water-reflection";
    f.code = 3;
    f.description = "Execution of the command buffer was aborted due to an error during execution.";
    f.encoders = {{"water-reflection", "faulted"}, {"forward-transparent", "pending"}};
    JAGE_CHECK(jage::rhi::describe_failure(f) == "command buffer water-reflection failed: code 3, Execution of the command buffer was aborted due to an error during execution.; encoder water-reflection faulted; encoder forward-transparent pending");
    log.begin_buffer();
    log.begin_buffer();
    JAGE_CHECK(log.in_flight() == 2 && log.failures() == 0);
    int described = 0, notes = 0, silent = 0;
    for (int i = 0; i < 1024; ++i) {
        const std::string text = log.record(f);
        if (text.empty()) ++silent;
        else if (text.find("water-reflection") != std::string::npos) ++described;
        else ++notes;
    }
    JAGE_CHECK(log.failures() == 1024 && described == 8 && notes == 1 && silent == 1015);
    log.end_buffer();
    JAGE_CHECK(log.in_flight() == 1);
    log.end_buffer();
    JAGE_CHECK(log.in_flight() == 0);
}

// A hang is dated by the lines of every process that shared the GPU: each described failure ends with its time, and the whole of a device's names its first and last.
JAGE_TEST(reference, a_failure_names_its_time_and_a_log_its_total) {
    constexpr std::int64_t kFirst = 1'798'372'729'003'000'000, kLast = kFirst + 93'115'000'000;  // 2026-12-27 11:58:49.003 UTC, and 93.115 s later
    jage::rhi::GpuFailureLog log;
    JAGE_CHECK(log.summary().empty());
    jage::rhi::CommandBufferFailure f;
    f.label = "copies";
    f.code = 2;
    f.description = "Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang)";
    f.encoders = {{"", "faulted"}};
    f.wall_ns = kFirst;
    const std::string own = log.record(f);
    JAGE_CHECK(own.ends_with("; encoder (unnamed) faulted; at 11:58:49.003 UTC") && !jage::rhi::names_gpu_recovery(own));
    f.description = "Discarded (victim of GPU error/recovery) (00000005:kIOGPUCommandBufferCallbackErrorInnocentVictim)";
    f.encoders = {{"copies", "affected"}};
    for (int i = 0; i < 22; ++i) {
        f.wall_ns = kFirst + (i + 1) * 95'000'000ll;
        JAGE_CHECK(jage::rhi::names_gpu_recovery(jage::rhi::describe_failure(f)));
        (void)log.record(f);
    }
    f.wall_ns = kLast;
    (void)log.record(f);
    JAGE_CHECK(log.summary() == "24 command buffers of this device failed on the GPU, 23 of them discarded for other work; the first at 11:58:49.003 UTC, the last at 12:00:22.118 UTC");
    // a discarded buffer's end lies centuries after its start: no time on the GPU
    JAGE_CHECK(jage::rhi::failed_gpu_ms(61'002.5, 6'145'818'159.375) == 0.0 && jage::rhi::failed_gpu_ms(0, 5) == 0.0 && jage::rhi::failed_gpu_ms(7, 6) == 0.0);
    JAGE_CHECK(jage::rhi::failed_gpu_ms(10.0, 10.125) == 125.0);
}

namespace {
jage::rhi::CommandBufferFailure hang_of(std::string label, bool own) {
    jage::rhi::CommandBufferFailure f;
    f.label = std::move(label);
    f.description = own ? "Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang)" : "Discarded (victim of GPU error/recovery) (00000005:kIOGPUCommandBufferCallbackErrorInnocentVictim)";
    if (own) f.encoders = {{f.label, "faulted"}};
    f.wall_ns = 1'798'372'729'003'000'000;
    return f;
}
}  // namespace

JAGE_TEST(reference, a_hang_pauses_the_work_until_an_empty_buffer_comes_back) {
    using jage::rhi::GpuHangGuard;
    using Step = GpuHangGuard::Step;
    constexpr std::int64_t kMs = 1'000'000;
    GpuHangGuard guard;
    JAGE_CHECK(guard.next(0) == Step::Go && !guard.closed() && guard.pauses(0).count == 0);
    jage::rhi::CommandBufferFailure fault;
    fault.label = "sky";
    fault.description = "Caused GPU Address Fault Error (0000000b:kIOGPUCommandBufferCallbackErrorPageFault)";
    JAGE_CHECK(guard.failed(fault, 9, 0).empty() && guard.next(0) == Step::Go);
    JAGE_CHECK(guard.failed(hang_of("forward", true), 10, 0) == "the graphics card stopped answering at 11:58:49.003 UTC with forward on it (hang 1 of this device): drawing waits until it answers");
    JAGE_CHECK(guard.failed(hang_of("bloom", false), 11, 100 * kMs).empty());  // under way at the hang
    JAGE_CHECK(guard.next(300 * kMs) == Step::Refuse && guard.next(350 * kMs) == Step::Ask && guard.next(351 * kMs) == Step::Refuse);
    JAGE_CHECK(guard.answered(false, 12, 360 * kMs, 0).empty() && guard.next(609 * kMs) == Step::Refuse && guard.next(610 * kMs) == Step::Ask);
    JAGE_CHECK(guard.answered(true, 12, 620 * kMs, 1'798'372'730'000'000'000) == "the graphics card answers again at 11:58:50.000 UTC: drawing goes on after 0.62 s");
    JAGE_CHECK(guard.next(621 * kMs) == Step::Go && guard.failed(hang_of("forward", true), 12, 622 * kMs).empty() && guard.next(623 * kMs) == Step::Go);
    JAGE_CHECK(guard.lost().empty() && pauses_text(guard.pauses(0)) == "the graphics card stopped answering once, drawing waited 0.62 s for it");
}

JAGE_TEST(reference, a_paused_watch_gives_the_recovery_buffer_time_to_answer) {
    using jage::rhi::GpuHangGuard;
    using Step = GpuHangGuard::Step;
    constexpr std::int64_t tick = 250'000'000;
    GpuHangGuard guard;
    (void)guard.failed(hang_of("forward", false), 1, 0);
    JAGE_CHECK(guard.next(tick) == Step::Ask);
    JAGE_CHECK(guard.next(4801 * tick) == Step::Refuse && guard.lost().empty());
    JAGE_CHECK(!guard.answered(true, 2, 4802 * tick, 0).empty() && guard.next(4803 * tick) == Step::Go);
}

JAGE_TEST(reference, work_that_hangs_the_card_again_and_again_loses_the_device) {
    using jage::rhi::GpuHangGuard;
    using Step = GpuHangGuard::Step;
    constexpr std::int64_t kSecond = 1'000'000'000;
    // a hang at each second of `hangs`, the card answering after each; what the guard says at the end of the last one
    const auto run = [&](std::initializer_list<bool> hangs, bool clean_between) {
        GpuHangGuard guard;
        std::int64_t now = 0;
        std::uint64_t seq = 0;
        Step last = Step::Go;
        for (const bool own : hangs) {
            now += kSecond;
            if (clean_between) guard.completed("forward", ++seq);
            else guard.completed("depth", ++seq);
            (void)guard.failed(hang_of("forward", own), ++seq, now);
            last = guard.next(now + kSecond / 2);
            if (last == Step::Ask) (void)guard.answered(true, ++seq, now + kSecond / 2, 0);
        }
        return std::pair(last, guard.lost());
    };
    JAGE_CHECK(run({true}, false).first == Step::Ask);
    const auto [step, text] = run({true, true}, false);
    JAGE_CHECK(step == Step::Lost && text == "the graphics card stopped answering 2 times in a row with forward on it; no more work goes to it, so that the desktop keeps working");
    JAGE_CHECK(run({true, true, true, true}, true).first == Step::Ask);
    JAGE_CHECK(run({false, false}, false).first == Step::Ask && run({false, false, false}, false).first == Step::Lost);
    JAGE_CHECK(run({false, false, false, false, false}, true).second.empty());
    // the empty buffer stays away
    GpuHangGuard silent;
    (void)silent.failed(hang_of("forward", false), 1, 0);
    JAGE_CHECK(silent.next(kSecond) == Step::Ask);
    for (std::int64_t t = kSecond + kSecond / 4; t < 6 * kSecond; t += kSecond / 4) JAGE_CHECK(silent.next(t) == Step::Refuse);
    JAGE_CHECK(silent.next(6 * kSecond - 1) == Step::Refuse && silent.next(6 * kSecond) == Step::Lost);
    JAGE_CHECK(silent.lost() == "the graphics card did not answer for 5 seconds after it stopped with forward on it" && silent.answered(true, 2, 7 * kSecond, 0).empty() && silent.next(8 * kSecond) == Step::Lost);
}

// A handler whose device is gone records into one process-wide log: the cap of eight descriptions holds for all of them together.
JAGE_TEST(reference, orphaned_failures_share_one_log_with_the_cap_of_eight) {
    jage::rhi::CommandBufferFailure f;
    f.label = "orphan";
    f.code = 3;
    JAGE_CHECK(jage::rhi::orphaned_failures() == 0);
    int described = 0, notes = 0, silent = 0;
    for (int i = 0; i < 100; ++i) {
        const std::string text = jage::rhi::record_orphaned_failure(f);
        if (text.empty()) ++silent;
        else if (text.find("command buffer orphan failed") != std::string::npos) ++described;
        else ++notes;
    }
    JAGE_CHECK(jage::rhi::orphaned_failures() == 100 && described == 8 && notes == 1 && silent == 91);
}

// The pipeline cache directory is shared by every process of a user.
namespace {

// `jage rhi-reference` on one cache directory; the misses it reports, -1 when it failed
int reference_run(const std::string& dir, const std::string& only, p::ProcessResult& res) {
#if defined(JAGE_RHI_VULKAN)
    const std::string_view args[] = {"rhi-reference", "--backend", "vulkan", "--no-validation", "--case", only, "--pipeline-cache", dir};
#else
    const std::string_view args[] = {"rhi-reference", "--no-validation", "--case", only, "--pipeline-cache", dir};
#endif
    if (!jage::test::run_process(JAGE_CLI_BINARY, args, res)) return -1;
    const std::size_t at = res.stdout_text.find("pipeline misses this run ");
    return at == std::string::npos ? -1 : std::atoi(res.stdout_text.c_str() + at + 25);
}

bool cache_quiet(const p::ProcessResult& res) {
    const bool quiet = res.stderr_text.find("pipeline cache") == std::string::npos;
    if (!quiet) std::printf("    %s", res.stderr_text.c_str());
    return quiet;
}

std::vector<std::string> raster_cases() {
    std::vector<std::string> cases;
    for (const r::ReferenceCase& c : r::reference_cases()) if (c.needs_raster) cases.emplace_back(c.name);
    return cases;
}

    // no private native_backend() helper; tests use jage::test::require_native_backend / create_native_device

int g_cache_warnings = 0;
void count_cache_warnings(const jage::core::Diagnostic& d, void*) {
    if (d.message.find("pipeline cache") != std::string_view::npos) {
        ++g_cache_warnings;
        std::printf("    [rhi] %.*s\n", static_cast<int>(d.message.size()), d.message.data());
    }
}

}  // namespace

// Two processes with different pipelines alternate on one directory, each keeping the other's pipelines cached; then one `jage rhi-reference`
// per raster case at once on an empty directory, and a fourth round misses nothing.
JAGE_TEST(pipelinecache, concurrent_writers_keep_the_archive_loadable) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    const std::vector<std::string> cases = raster_cases();
    JAGE_CHECK(cases.size() >= 4);
    const jage::test::TempDir dir_tmp_2("pipeline-cache", false);
    const std::string& dir = dir_tmp_2.path();
    {
        const std::string a = "triangle", b = "blend";  // different pipelines; this pair made Metal's repack fail
        const jage::test::TempDir alternate_tmp_3("pipeline-alternate", false);
        const std::string& alternate = alternate_tmp_3.path();  // its own directory: the rounds below create theirs from several processes at once
        p::ProcessResult res;
        const int a1 = reference_run(alternate, a, res);
        JAGE_CHECK(a1 > 0 && cache_quiet(res));
        const int b1 = reference_run(alternate, b, res);
        JAGE_CHECK(b1 > 0 && cache_quiet(res));
        const int a2 = reference_run(alternate, a, res);
        JAGE_CHECK(a2 == 0 && cache_quiet(res));
        const int b2 = reference_run(alternate, b, res);
        JAGE_CHECK(b2 == 0 && cache_quiet(res));
        std::printf("    %s %d then %d misses, %s %d then %d\n", a.c_str(), a1, a2, b.c_str(), b1, b2);
        (void)p::remove_directory(alternate);
    }
    for (int round = 0; round < 4; ++round) {
        std::vector<p::ProcessResult> results(cases.size());
        std::vector<int> misses(cases.size(), -1);
        std::vector<jage::test::Thread> runs;
        for (std::size_t i = 0; i < cases.size(); ++i) runs.emplace_back([&, i] { misses[i] = reference_run(dir, cases[i], results[i]); });
        for (jage::test::Thread& t : runs) t.join();
        for (std::size_t i = 0; i < cases.size(); ++i) {
            JAGE_CHECK(misses[i] >= 0 && cache_quiet(results[i]));
            if (round == 3 && misses[i] != 0) std::printf("    round 4, %s: %d misses\n", cases[i].c_str(), misses[i]);
            if (round == 3) JAGE_CHECK(misses[i] == 0);
        }
    }
    g_cache_warnings = 0;
    jage::core::set_diagnostic_sink(&count_cache_warnings, nullptr);
    r::DeviceDesc dd = suite_desc();
    dd.pipeline_cache_directory = dir;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    const std::string stored = dev != nullptr ? dev->pipeline_cache_directory() : dir;  // Metal: a subdirectory per shader validation mode
    const bool opened = dev != nullptr && stored.starts_with(dir);
    dev.reset();
    jage::test::install_sink();
    JAGE_CHECK(opened && g_cache_warnings == 0);
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(stored, files));
    bool archive = false, leftovers = false;
    for (const p::FileInfo& f : files) {
        if ((f.name.starts_with("pipelines") && (f.name.ends_with(".metallib") || f.name.ends_with(".bin"))) && f.size > 0) archive = true;
        if (f.name.find(".tmp-") != std::string::npos) leftovers = true;
    }
    JAGE_CHECK(archive && !leftovers);
    // on Windows this program runs on the system's D3D12 and jage on the one it ships: opening the folder here took nothing from jage
    p::ProcessResult after;
    for (const std::string& c : cases) JAGE_CHECK(reference_run(dir, c, after) == 0 && cache_quiet(after));
    (void)p::remove_directory(dir);
}

// Without the validation layer: a device that added compute and render pipelines to its archive stores them when it is destroyed, no flush called.
JAGE_TEST(archive, a_device_stores_its_pipelines_when_destroyed) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    const jage::test::TempDir dir_tmp_4("pipeline-teardown", false);
    const std::string& dir = dir_tmp_4.path();
    r::DeviceDesc dd = suite_desc();
    dd.pipeline_cache_directory = dir;
    std::string stored_in = dir;  // Metal: a subdirectory per shader validation mode
    const auto run = [&](int& misses, bool& compute) {
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        if (dev == nullptr) return false;
        stored_in = dev->pipeline_cache_directory();
        bool ok = true;
        misses = 0;
        for (const r::ReferenceCase& c : r::reference_cases()) {
            std::vector<std::uint8_t> out;
            std::string error;
            if (!r::render_reference(*dev, c, out, error)) { std::printf("    %s: %s\n", std::string(c.name).c_str(), error.c_str()); ok = false; }
            const int m = static_cast<int>(dev->frame_stats().pipeline_misses);
            misses += m;
            if (c.compute && m > 0) compute = true;
        }
        const std::int64_t t0 = p::monotonic_ns();
        dev.reset();
        std::printf("    %d misses, device destroyed in %.1f ms\n", misses, static_cast<double>(p::monotonic_ns() - t0) * 1e-6);
        return ok;
    };
    int first = -1, second = -1;
    bool compute = false, unused = false;
    JAGE_CHECK(run(first, compute) && first > 1 && compute);
    std::vector<p::FileInfo> files;
    JAGE_CHECK(stored_in.starts_with(dir) && p::list_directory(stored_in, files));
    bool stored = false;
    for (const p::FileInfo& f : files) stored = stored || (f.name.starts_with("pipelines-") && (f.name.ends_with(".metallib") || f.name.ends_with(".bin")) && f.size > 0);
    JAGE_CHECK(stored);
    JAGE_CHECK(run(second, unused) && second == 0);
    (void)p::remove_directory(dir);
}

#if defined(__APPLE__)
// Concurrent pruning of a shared Metal pipeline archive during load_pipeline_archives neither crashes nor warns.
JAGE_TEST(archive, a_metal_archive_pruned_during_load_never_crashes_or_warns) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    std::string validation;
    if (p::get_env("MTL_SHADER_VALIDATION", validation) && validation == "1") { std::printf("    MTL_SHADER_VALIDATION is 1, no binary archive: skipped\n"); return; }
    const r::ReferenceCase& tri = r::reference_cases()[1];
    JAGE_CHECK(tri.name == "triangle");
    const jage::test::TempDir dir_tmp("pipeline-prune-race", false);
    const std::string& dir = dir_tmp.path();
    r::DeviceDesc dd = suite_desc();
    dd.pipeline_cache_directory = dir;
    std::string stored_in = dir;
    auto seed_archive = [&]() -> bool {
        (void)p::remove_directory(dir);
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return false;
        if (dev->capabilities().backend != r::Backend::Metal) {
            std::printf("    not Metal: skipped\n");
            return false;
        }
        stored_in = dev->pipeline_cache_directory();
        std::vector<std::uint8_t> out;
        std::string error;
        JAGE_CHECK(r::render_reference(*dev, tri, out, error));
        JAGE_CHECK(dev->frame_stats().pipeline_misses >= 1);
        dev.reset();
        std::vector<p::FileInfo> files;
        bool has_archive = false;
        if (p::list_directory(stored_in, files))
            for (const p::FileInfo& f : files) has_archive = has_archive || (f.name.starts_with("pipelines-") && f.name.ends_with(".metallib") && f.size > 0);
        JAGE_CHECK(has_archive);
        return true;
    };
    auto check_no_temp = [&] {
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::list_directory(stored_in, files));
        for (const p::FileInfo& f : files) JAGE_CHECK(f.name.find(".tmp-load-") == std::string::npos);
    };
    struct LoadResult { std::uint64_t hits = 0, misses = 99; };
    auto check_load = [&](bool before_stage, bool expect_hit) -> LoadResult {
        std::string diags;
        void* prev_user = nullptr;
        const auto prev = jage::core::diagnostic_sink(&prev_user);
        jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.severity >= jage::core::Severity::Warning && d.subsystem == "rhi")
                static_cast<std::string*>(u)->append(d.message).append("\n");
        }, &diags);
        r::metal_faults::unlink_next_archive_on_load(before_stage);
        struct Disarm { ~Disarm() { r::metal_faults::clear_unlink_archive_on_load(); } } disarm;
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        LoadResult out_res;
        if (dev != nullptr) {
            std::vector<std::uint8_t> out;
            std::string error;
            JAGE_CHECK(r::render_reference(*dev, tri, out, error));
            out_res.hits = dev->pipeline_cache_stats().hits;
            out_res.misses = dev->frame_stats().pipeline_misses;
            dev.reset();
        }
        jage::core::replace_diagnostic_sink(prev, prev_user);
        JAGE_CHECK(diags.empty());
        if (expect_hit) JAGE_CHECK(out_res.hits >= 1 && out_res.misses == 0);
        else JAGE_CHECK(out_res.hits == 0 && out_res.misses >= 1);
        check_no_temp();
        return out_res;
    };
    if (!seed_archive()) { (void)p::remove_directory(dir); return; }
    const LoadResult after = check_load(false, true);
    JAGE_CHECK(seed_archive());
    const LoadResult before = check_load(true, false);
    std::printf("    metal archive prune-during-load: after-stage %llu hits / %llu misses, before-stage %llu hits / %llu misses\n",
                static_cast<unsigned long long>(after.hits), static_cast<unsigned long long>(after.misses),
                static_cast<unsigned long long>(before.hits), static_cast<unsigned long long>(before.misses));
    (void)p::remove_directory(dir);
}
#endif

// A process with the Metal shader validation layer never loads an archive stored without it: Metal crashed in MTLMetalScriptBuilder::initFromScript.
JAGE_TEST(archive, shader_validation_never_loads_an_archive_stored_without_it) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    const jage::test::TempDir dir_tmp_5("pipeline-validation", false);
    const std::string& dir = dir_tmp_5.path();
    p::ProcessResult res;
    int misses[4] = {};
    const char* layer[4] = {"0", "1", "1", "0"};
    for (int i = 0; i < 4; ++i) {
        JAGE_CHECK(p::set_env("MTL_SHADER_VALIDATION", layer[i]));
        misses[i] = reference_run(dir, "triangle", res);
        if (misses[i] < 0) std::printf("    run %d (shader validation %s) exited %d\n", i, layer[i], res.exit_code);
    }
    JAGE_CHECK(p::set_env("MTL_SHADER_VALIDATION", "0"));
    std::printf("    misses %d, %d with the layer, %d with it again, %d without\n", misses[0], misses[1], misses[2], misses[3]);
    JAGE_CHECK(misses[0] > 0 && misses[1] >= 0 && misses[2] == 0 && misses[3] == 0);
    (void)p::remove_directory(dir);
}

// Bug: Metal looked every pipeline up in every archive of the directory, and a validated process aborted on two of them in one list; a hit
// is served by the one archive whose key list names it (fail_on_archive_miss), a miss looks up the own archive at most, never two.
JAGE_TEST(archive, a_pipeline_is_looked_up_in_the_one_archive_that_holds_it) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    const jage::test::TempDir dir_tmp_6("pipeline-lookup", false);
    const std::string& dir = dir_tmp_6.path();
    r::DeviceDesc dd = suite_desc();
    dd.pipeline_cache_directory = dir;
    const auto render = [](r::Device& dev, std::string_view name, std::uint32_t& misses, std::uint32_t& lookups) {
        for (const r::ReferenceCase& c : r::reference_cases()) {
            if (std::string_view(c.name) != name) continue;
            std::vector<std::uint8_t> out;
            std::string error;
            const bool ok = r::render_reference(dev, c, out, error);
            if (!ok) std::printf("    %s: %s\n", std::string(c.name).c_str(), error.c_str());
            misses = dev.frame_stats().pipeline_misses;
            lookups = dev.frame_stats().pipeline_archive_lookups;
            return ok;
        }
        return false;
    };
    std::uint32_t m = 0, l = 0;
    for (const std::string_view name : {"triangle", "depth"}) {  // two archives, one pipeline each
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        const bool ok = dev != nullptr && render(*dev, name, m, l);
        std::printf("    storing device, %s: %u misses in %u archives\n", std::string(name).c_str(), m, l);
        JAGE_CHECK(ok && m == 1 && l <= 1);
    }
    dd.fail_on_archive_miss = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    std::uint32_t tm = 0, tl = 0, dm = 0, dl = 0, bm = 0, bl = 0;
    JAGE_CHECK(render(*dev, "triangle", tm, tl) && render(*dev, "depth", dm, dl) && render(*dev, "blend", bm, bl));
    std::printf("    triangle %u misses in %u archives, depth %u in %u, blend %u in %u\n", tm, tl, dm, dl, bm, bl);
    JAGE_CHECK(tm == 0 && tl == 1 && dm == 0 && dl == 1 && bm == 1 && bl <= 1);  // a miss: Metal its own archive, D3D12 none
    dev.reset();
    (void)p::remove_directory(dir);
}

// Bug: flushing Metal's archive twice on one device with misses between failed with MTLBinaryArchiveDomain 3 once depth-only and colour pipelines mixed.
JAGE_TEST(archive, flushing_twice_on_one_device_stores_both_batches_without_warning) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    const jage::test::TempDir dir_tmp("pipeline-two-flushes", false);
    const std::string& dir = dir_tmp.path();
    r::DeviceDesc dd = suite_desc();
    dd.pipeline_cache_directory = dir;

    std::string diags;
    void* prev_user = nullptr;
    const auto prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity >= jage::core::Severity::Warning && d.subsystem == "rhi" && d.message.find("pipeline cache") != std::string::npos)
            static_cast<std::string*>(u)->append(d.message).append("\n");
    }, &diags);

    const auto render = [](r::Device& dev, std::string_view name, std::uint32_t& misses) {
        for (const r::ReferenceCase& c : r::reference_cases()) {
            if (std::string_view(c.name) != name) continue;
            std::vector<std::uint8_t> out;
            std::string error;
            const bool ok = r::render_reference(dev, c, out, error);
            if (!ok) std::printf("    %s: %s\n", std::string(c.name).c_str(), error.c_str());
            misses = dev.frame_stats().pipeline_misses;
            return ok;
        }
        return false;
    };
    const auto make_depth_only = [](r::Device& dev, std::uint32_t& misses) {
        std::vector<r::ShaderBinding> vb;
        std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(dev, r::shader_target(dev), "vsMain", r::ShaderStage::Vertex, vb);
        if (vs == nullptr) return false;
        const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
        const r::VertexBufferLayout layout{12, false, false};
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.attributes = std::span(&attribute, 1);
        pd.vertex_buffers = std::span(&layout, 1);
        pd.color_count = 0;
        pd.depth_format = r::Format::D32Float;
        pd.depth = {true, true, r::CompareOp::Less, {}};
        pd.name = "depth-only-archive";
        const std::uint32_t before = dev.frame_stats().pipeline_misses;
        const r::PipelineHandle h = dev.create_graphics_pipeline(pd);
        misses = dev.frame_stats().pipeline_misses - before;
        if (!h.valid()) return false;
        dev.destroy(h);
        return true;
    };

    std::string stored_in = dir;
    r::Backend dev_backend = r::Backend::Null;
    {
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        if (dev != nullptr) {
            dev_backend = dev->capabilities().backend;
            stored_in = dev->pipeline_cache_directory();
            std::uint32_t m_shadow = 0, m_tri = 0, m_depth = 0, m_blend = 0, m_comp = 0;
            JAGE_CHECK(make_depth_only(*dev, m_shadow) && m_shadow == 1);
            JAGE_CHECK(render(*dev, "triangle", m_tri) && m_tri == 1);
            dev->pipeline_cache_flush();
            JAGE_CHECK(render(*dev, "depth", m_depth) && m_depth == 1);
            JAGE_CHECK(render(*dev, "blend", m_blend) && m_blend == 1);
            JAGE_CHECK(render(*dev, "compute", m_comp) && m_comp == 1);
            dev->pipeline_cache_flush();
            // Re-creating a pipeline from the first flush on the same device compiles nothing.
            std::uint32_t m_shadow_again = 99;
            JAGE_CHECK(make_depth_only(*dev, m_shadow_again) && m_shadow_again == 0);
            // stored counts both batches; the device's own stored pipelines are its misses, never hits
            const r::PipelineCacheStats s = dev->pipeline_cache_stats();
            std::printf("    one device, two flushes: %u archives, %u hits, %u misses, %u stored\n", s.archives, s.hits, s.misses, s.stored);
            JAGE_CHECK(s.archives == 0 && s.hits == 0 && s.misses == 5 && s.stored == 5);
            dev.reset();
        }
    }

    if (dev_backend == r::Backend::Metal) {
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::list_directory(stored_in, files));
        int archives = 0, keys = 0;
        for (const p::FileInfo& f : files) {
            if (f.name.starts_with("pipelines-") && f.name.ends_with(".metallib") && f.size > 0) ++archives;
            if (f.name.starts_with("pipelines-") && f.name.ends_with(".keys") && f.size > 0) ++keys;
        }
        JAGE_CHECK(archives >= 2 && keys >= 2);
    }

    dd.fail_on_archive_miss = true;
    {
        std::unique_ptr<r::Device> dev2 = r::create_device(dd);
        JAGE_CHECK(dev2 != nullptr);
        if (dev2 != nullptr) {
            std::uint32_t m_shadow = 99, m_tri = 99, m_depth = 99, m_blend = 99, m_comp = 99;
            JAGE_CHECK(make_depth_only(*dev2, m_shadow) && m_shadow == 0);
            JAGE_CHECK(render(*dev2, "triangle", m_tri) && m_tri == 0);
            JAGE_CHECK(render(*dev2, "depth", m_depth) && m_depth == 0);
            JAGE_CHECK(render(*dev2, "blend", m_blend) && m_blend == 0);
            JAGE_CHECK(render(*dev2, "compute", m_comp) && m_comp == 0);
            const r::PipelineCacheStats s = dev2->pipeline_cache_stats();
            std::printf("    next device: %u archives, %u hits, %u misses\n", s.archives, s.hits, s.misses);
            JAGE_CHECK(s.archives >= 1 && s.hits == 5 && s.misses == 0);
            dev2.reset();
        }
    }

    jage::core::replace_diagnostic_sink(prev, prev_user);
    if (!diags.empty()) std::printf("    warnings:\n%s", diags.c_str());
    JAGE_CHECK(diags.empty());
    (void)p::remove_directory(dir);
}

// A replay's list without what the start already made: the other pipelines and the shaders they ask for stay.
JAGE_TEST(lists, a_list_without_the_pipelines_already_made_keeps_the_rest_and_its_shaders) {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    const std::uint8_t code[4] = {1, 2, 3, 4};
    r::ShaderDesc vd;
    vd.code = code;
    vd.code_hash = 0x5333'0000'0000'0001ull;
    vd.name = "subtract-vs";
    r::ShaderDesc fd = vd;
    fd.stage = r::ShaderStage::Fragment;
    fd.code_hash = 0x5333'0000'0000'0002ull;
    fd.name = "subtract-fs";
    r::ShaderDesc other = fd;
    other.code_hash = 0x5333'0000'0000'0003ull;
    r::record_pipelines(true);
    std::unique_ptr<r::ShaderObject> vs = dev->create_shader(vd), fs = dev->create_shader(fd);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) { r::record_pipelines(false); return; }
    const auto make = [&](const r::ShaderObject* f, r::Format format) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = f;
        pd.color_formats[0] = format;
        pd.name = "subtracted";
        const r::PipelineHandle h = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(h.valid());
        dev->destroy(h);
    };
    make(fs.get(), r::Format::RGBA8Unorm);
    const std::vector<std::uint8_t> made = r::recorded_pipelines();
    std::unique_ptr<r::ShaderObject> fs2 = dev->create_shader(other);
    JAGE_CHECK(fs2 != nullptr);
    make(fs.get(), r::Format::RGBA16Float);
    if (fs2 != nullptr) make(fs2.get(), r::Format::RGBA8Unorm);
    r::record_pipelines(false);
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    const std::vector<std::uint8_t> rest = r::subtract_pipeline_lists(list, made);
    std::printf("    %zu listed, %zu made, %zu left\n", r::pipeline_list_size(list), r::pipeline_list_size(made), r::pipeline_list_size(rest));
    JAGE_CHECK(r::pipeline_list_size(rest) == r::pipeline_list_size(list) - r::pipeline_list_size(made) && r::pipeline_list_size(made) >= 1);
    JAGE_CHECK(r::merge_pipeline_lists(rest, made) == list);  // the made pipeline is all that went; the second fragment shader's record stayed
    const std::vector<std::uint8_t> none = r::subtract_pipeline_lists(list, list);
    JAGE_CHECK(r::pipeline_list_size(none) == 0 && none == r::subtract_pipeline_lists({}, {}));  // the start's shaders go with its pipelines
    JAGE_CHECK(r::subtract_pipeline_lists(list, {}) == list && r::pipeline_list_size(r::subtract_pipeline_lists({}, list)) == 0);
}

// A list read by name (manual 08, "Pipeline lists: reading one"): each pipeline with its shaders' entries, formats and samples.
JAGE_TEST(lists, a_list_names_its_pipelines_by_their_shader_records) {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    const std::uint8_t code[4] = {1, 2, 3, 4};
    static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float2, 12, 0, "TEXCOORD", 0}};
    const r::ShaderBinding frame_binding[] = {{"gNamedFrame", r::BindingKind::StorageBuffer, 0, 0, 0, true}};
    r::ShaderDesc unlisted;
    unlisted.code = code;
    unlisted.code_hash = 0x5555'0000'0000'0009ull;
    unlisted.stage = r::ShaderStage::Compute;
    unlisted.entry = "csUnlisted";
    std::unique_ptr<r::ShaderObject> before = dev->create_shader(unlisted);  // made before the recording: its record is missing
    r::record_pipelines(true);
    r::ShaderDesc vd;
    vd.code = code;
    vd.code_hash = 0x5555'0000'0000'0001ull;
    vd.entry = "vsNamed";
    r::ShaderDesc fd = vd;
    fd.stage = r::ShaderStage::Fragment;
    fd.code_hash = 0x5555'0000'0000'0002ull;
    fd.entry = "fsNamed";
    r::ShaderDesc cd = vd;
    cd.stage = r::ShaderStage::Compute;
    cd.code_hash = 0x5555'0000'0000'0003ull;
    cd.entry = "csNamed";
    cd.bindings = frame_binding;
    std::unique_ptr<r::ShaderObject> vs = dev->create_shader(vd), fs = dev->create_shader(fd), cs = dev->create_shader(cd);
    JAGE_CHECK(vs != nullptr && fs != nullptr && cs != nullptr && before != nullptr);
    if (vs == nullptr || fs == nullptr || cs == nullptr || before == nullptr) { r::record_pipelines(false); return; }
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.fragment = fs.get();
    pd.attributes = attrs;
    pd.color_formats[0] = r::Format::RGBA16Float;
    pd.depth_format = r::Format::D32Float;
    pd.depth = {true, true, r::CompareOp::Less, {}};
    pd.raster.cull = r::CullMode::Back;
    pd.samples = 4;
    pd.alpha_to_coverage = true;
    const r::PipelineHandle lit = dev->create_graphics_pipeline(pd);
    r::GraphicsPipelineDesc depth_only;
    depth_only.vertex = vs.get();
    depth_only.color_count = 0;
    depth_only.depth_format = r::Format::D32Float;
    depth_only.depth = {true, true, r::CompareOp::Less, {}};
    const r::PipelineHandle shadow = dev->create_graphics_pipeline(depth_only);
    r::ComputePipelineDesc cpd;
    cpd.compute = cs.get();
    const r::PipelineHandle kernel = dev->create_compute_pipeline(cpd);
    cpd.compute = before.get();
    const r::PipelineHandle orphan = dev->create_compute_pipeline(cpd);
    r::record_pipelines(false);
    for (const r::PipelineHandle h : {lit, shadow, kernel, orphan}) { JAGE_CHECK(h.valid()); dev->destroy(h); }
    const std::vector<std::uint8_t> list = r::recorded_pipelines();
    const std::vector<r::ListedPipeline> named = r::describe_pipeline_list(list);
    std::vector<std::string> lines;
    for (const r::ListedPipeline& lp : named) { lines.push_back(r::listed_pipeline_line(lp)); std::printf("    %s\n", lines.back().c_str()); }
    const auto has = [&](std::string_view line) { return std::find(lines.begin(), lines.end(), line) != lines.end(); };
    JAGE_CHECK(named.size() == 4);
    JAGE_CHECK(has("graphics vsNamed 55550000 + fsNamed 55550000, 2 attributes, rgba16-float, depth d32-float, 4 samples, cull back, depth test write, alpha to coverage"));
    JAGE_CHECK(has("graphics vsNamed 55550000, 0 attributes, depth d32-float, 1 sample, cull back, depth test write"));
    JAGE_CHECK(has("compute csNamed 55550000 (gNamedFrame)"));
    JAGE_CHECK(has("compute unnamed 5555000000000009"));
    for (const r::ListedPipeline& lp : named) {
        if (lp.first_key == unlisted.code_hash) JAGE_CHECK(lp.compute && lp.first_entry.empty() && lp.first_binding.empty());
        if (lp.second_key == fd.code_hash) JAGE_CHECK(lp.alpha_to_coverage && lp.attributes == 2 && lp.samples == 4 && lp.color_formats.size() == 1 && lp.color_formats[0] == r::Format::RGBA16Float && lp.second_entry == "fsNamed");
    }
    // a list cut inside its second record gives the first, a compute record (sorted: compute, graphics, shaders)
    JAGE_CHECK(list.size() > 12);
    const std::size_t first = list.size() > 12 ? (std::size_t{list[8]} | std::size_t{list[9]} << 8 | std::size_t{list[10]} << 16 | std::size_t{list[11]} << 24) : 0;
    const std::vector<r::ListedPipeline> cut = r::describe_pipeline_list(std::span<const std::uint8_t>(list.data(), std::min(list.size(), 12 + first + 6)));
    std::printf("    %zu pipelines in the whole list, %zu before the cut\n", named.size(), cut.size());
    JAGE_CHECK(cut.size() == 1 && cut[0].compute && r::describe_pipeline_list(std::span<const std::uint8_t>(list.data(), 4)).empty());
    // the command: one line a pipeline and the count, --minus of itself none, a file that is no list exit 1, no list given exit 2
    const jage::test::TempDir dir_tmp_7("rhi-pipelines", false);
    const std::string& dir = dir_tmp_7.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string file = p::join(dir, "named.pipelines"), text = p::join(dir, "text.txt");
    JAGE_CHECK(p::write_file(file, list) && p::write_text(text, "not a list\n"));
    p::ProcessResult res;
    const std::string_view show[] = {"rhi-pipelines", file};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, show, res));
    JAGE_CHECK(res.stdout_text.find("compute csNamed 55550000 (gNamedFrame)\n") != std::string::npos && res.stdout_text.ends_with("\n4 pipelines\n"));
    const std::string_view minus[] = {"rhi-pipelines", file, "--minus", file};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, minus, res) && res.stdout_text == "0 pipelines\n");
    const std::string_view json[] = {"rhi-pipelines", file, "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, json, res) && res.stdout_text.starts_with("{") && res.stdout_text.find("\"count\": 4") != std::string::npos);
    // every field of ListedPipeline: the lit pipeline covers by alpha, the depth-only one does not, neither has a stencil
    const auto count_of = [&](std::string_view s) { std::size_t n = 0; for (std::size_t at = res.stdout_text.find(s); at != std::string::npos; at = res.stdout_text.find(s, at + 1)) ++n; return n; };
    std::printf("    json: alpha_to_coverage true %zu, false %zu; stencil_enabled false %zu\n", count_of("\"alpha_to_coverage\": true"), count_of("\"alpha_to_coverage\": false"), count_of("\"stencil_enabled\": false"));
    JAGE_CHECK(count_of("\"alpha_to_coverage\": true") == 1 && count_of("\"alpha_to_coverage\": false") == 3 && count_of("\"stencil_enabled\": false") == 4 && count_of("\"capture_outputs\": []") == 4);
    const std::string_view not_list[] = {"rhi-pipelines", text};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, not_list, res, 1) && res.stdout_text == text + " is not a pipeline list\n");
    // a list of an older engine is named by its format, as the file and as --minus
    const std::string older = p::join(dir, "older.pipelines");
    JAGE_CHECK(p::write_file(older, std::vector<std::uint8_t>{'S', 'F', 'P', 'I', 'P', 'E', '0', '2', 4, 0, 0, 0, 'G', 1, 2, 3}));
    const std::string older_line = older + " is in format SFPIPE02; this engine reads SFPIPE04\n";
    const std::string_view show_older[] = {"rhi-pipelines", older};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, show_older, res, 1));
    std::printf("    an older list: %s", res.stdout_text.c_str());
    JAGE_CHECK(res.stdout_text == older_line);
    const std::string_view minus_older[] = {"rhi-pipelines", file, "--minus", older};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, minus_older, res, 1) && res.stdout_text == older_line);
    // failed read_file returns "is not a pipeline list" at once without inspecting stale or partial bytes
    const std::string missing = p::join(dir, "missing.pipelines");
    std::vector<std::uint8_t> stale = {'S', 'F', 'P', 'I', 'P', 'E', '0', '2', 4, 0, 0, 0};
    JAGE_CHECK(r::detail::read_pipeline_list_file(missing, stale) == missing + " is not a pipeline list" && stale.empty());
    const std::string_view show_missing[] = {"rhi-pipelines", missing};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, show_missing, res, 1) && res.stdout_text == missing + " is not a pipeline list\n");
    const std::string_view minus_missing[] = {"rhi-pipelines", file, "--minus", missing};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, minus_missing, res, 1) && res.stdout_text == missing + " is not a pipeline list\n");
    const std::string_view show_dir[] = {"rhi-pipelines", dir};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, show_dir, res, 1) && res.stdout_text == dir + " is not a pipeline list\n");
    const std::string_view none[] = {"rhi-pipelines"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, none, res, 2));
    // --json anywhere makes a wrong call's answer the one JSON document; --minus without its file says what it takes
    const std::string_view wrong_json[] = {"rhi-pipelines", file, "extra", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, wrong_json, res, 2) && res.stdout_text.starts_with("{") && res.stdout_text.find("\"status\": \"usage\"") != std::string::npos &&
               res.stdout_text.find("usage:") == std::string::npos);
    const std::string_view bare_minus[] = {"rhi-pipelines", file, "--minus"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bare_minus, res, 2) && res.stdout_text.starts_with("--minus takes a list file\n"));
    (void)p::remove_directory(dir);
}

// Bug: the recorder kept what an earlier start of the process made, so a second start's replay left out pipelines its new device never made.
JAGE_TEST(lists, a_recording_started_again_holds_nothing_an_earlier_device_made) {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    const std::uint8_t code[4] = {1, 2, 3, 4};
    const auto record_on = [&](r::Format format) {
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return;
        r::ShaderDesc vd;
        vd.code = code;
        vd.code_hash = 0x5444'0000'0000'0001ull;
        r::ShaderDesc fd = vd;
        fd.stage = r::ShaderStage::Fragment;
        fd.code_hash = 0x5444'0000'0000'0002ull;
        std::unique_ptr<r::ShaderObject> vs = dev->create_shader(vd), fs = dev->create_shader(fd);
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.color_formats[0] = format;
        const r::PipelineHandle h = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(h.valid());
        dev->destroy(h);
    };
    r::record_pipelines(true);
    record_on(r::Format::RGBA8Unorm);
    r::record_pipelines(false);
    const std::vector<std::uint8_t> first = r::recorded_pipelines();
    r::record_pipelines(true);
    const std::vector<std::uint8_t> again = r::recorded_pipelines();
    record_on(r::Format::RGBA16Float);
    r::record_pipelines(false);
    const std::vector<std::uint8_t> second = r::recorded_pipelines();
    std::printf("    first start %zu recorded, the second at its start %zu, at its end %zu\n", r::pipeline_list_size(first), r::pipeline_list_size(again), r::pipeline_list_size(second));
    JAGE_CHECK(r::pipeline_list_size(first) >= 1 && r::pipeline_list_size(again) == 0 && r::pipeline_list_size(second) == 1);
    JAGE_CHECK(r::subtract_pipeline_lists(first, again) == first);  // the second start's replay leaves out nothing the first made
}

// Bug: a create the device refused kept its record, so a replay left out a listed pipeline the start never made.
JAGE_TEST(lists, a_pipeline_the_device_refused_is_not_recorded_and_stays_in_the_replay) {
    static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
    static const r::VertexBufferLayout layouts[] = {{12, false}};
    const auto described = [](const r::ShaderObject& vs, const r::ShaderObject& fs) {
        r::GraphicsPipelineDesc d;
        d.attributes = attrs;
        d.vertex_buffers = layouts;
        d.vertex = &vs;
        d.fragment = &fs;
        d.color_formats[0] = r::Format::RGBA8Unorm;
        return d;
    };
    const auto refuse_and_make = [&](r::Device& dev, const r::ShaderObject& vs, const r::ShaderObject& fs, const r::ShaderObject& cs) {
        jage::core::ThreadErrorScope errors;
        r::record_pipelines(true);
        r::GraphicsPipelineDesc refused = described(vs, cs);
        refused.name = "refused";
        const r::PipelineHandle none = dev.create_graphics_pipeline(refused);
        r::GraphicsPipelineDesc valid = refused;
        valid.fragment = &fs;
        valid.name = "made";
        const r::PipelineHandle made = dev.create_graphics_pipeline(valid);
        r::record_pipelines(false);
        if (made.valid()) dev.destroy(made);
        const std::vector<std::uint8_t> list = r::recorded_pipelines();
        std::printf("    %s: refused %s with %llu errors, %zu recorded\n", std::string(r::backend_name(dev.capabilities().backend)).c_str(), none.valid() ? "made" : "returned none",
                    static_cast<unsigned long long>(errors.errors()), r::pipeline_list_size(list));
        JAGE_CHECK(!none.valid() && made.valid() && errors.errors() >= 1 && r::pipeline_list_size(list) == 1);
        return list;
    };
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    const std::uint8_t code[4] = {1, 2, 3, 4};
    r::ShaderDesc vd;
    vd.code = code;
    vd.code_hash = 0x5555'0000'0000'0001ull;
    r::ShaderDesc fd = vd;
    fd.stage = r::ShaderStage::Fragment;
    fd.code_hash = 0x5555'0000'0000'0002ull;
    r::ShaderDesc cd = vd;
    cd.stage = r::ShaderStage::Compute;
    cd.code_hash = 0x5555'0000'0000'0003ull;
    r::ShaderDesc same = fd;
    same.code_hash = cd.code_hash;  // a fragment shader under the compute shader's key: the refused pipeline's record, made
    std::unique_ptr<r::ShaderObject> vs = dev->create_shader(vd), fs = dev->create_shader(fd), cs = dev->create_shader(cd), fx = dev->create_shader(same);
    JAGE_CHECK(vs != nullptr && fs != nullptr && cs != nullptr && fx != nullptr);
    if (vs == nullptr || fs == nullptr || cs == nullptr || fx == nullptr) return;
    const std::vector<std::uint8_t> start = refuse_and_make(*dev, *vs, *fs, *cs);
    r::record_pipelines(true);
    const r::GraphicsPipelineDesc listed = described(*vs, *fx);
    const r::PipelineHandle h = dev->create_graphics_pipeline(listed);
    r::record_pipelines(false);
    JAGE_CHECK(h.valid());
    if (h.valid()) dev->destroy(h);
    const std::vector<std::uint8_t> refused_record = r::recorded_pipelines();
    const std::vector<std::uint8_t> census = r::merge_pipeline_lists(refused_record, start);
    const std::vector<std::uint8_t> replay = r::subtract_pipeline_lists(census, start);
    std::printf("    %zu listed, %zu made by the start, %zu left for the replay\n", r::pipeline_list_size(census), r::pipeline_list_size(start), r::pipeline_list_size(replay));
    JAGE_CHECK(r::pipeline_list_size(census) == 2 && r::pipeline_list_size(replay) == 1);
    JAGE_CHECK(r::pipeline_list_size(r::subtract_pipeline_lists(replay, refused_record)) == 0);  // what is left is the refused pipeline
    // the native device refuses the same description and records only what it made
    if (!jage::test::require_native_backend("the native device's pipeline refusal", suite_desc().backend)) return;
    std::unique_ptr<r::Device> native = r::create_device(suite_desc());
    JAGE_CHECK(native != nullptr);
    if (native == nullptr) return;
    if (!native->capabilities().compute) { std::printf("    the native refusal is skipped: the device class runs no compute stage, which the refused description passes as its fragment\n"); return; }
    struct Entry { const char* file; const char* entry; r::ShaderStage stage; };
    const Entry entries[] = {{"flat.slang", "vsMain", r::ShaderStage::Vertex}, {"flat.slang", "fsMain", r::ShaderStage::Fragment}, {"compute.slang", "csMain", r::ShaderStage::Compute}};
    const std::string rhi_lib = p::join(jage::shaders::engine_library_path(), "rhi");
    std::unique_ptr<r::ShaderObject> objects[3];
    for (std::size_t i = 0; i < 3; ++i) {
        jage::shaders::CompileRequest req;
        req.source_path = p::join(rhi_lib, entries[i].file);
        req.search_paths.push_back(rhi_lib);
        req.entry = entries[i].entry;
        req.stage = entries[i].stage == r::ShaderStage::Vertex ? jage::shaders::Stage::Vertex : entries[i].stage == r::ShaderStage::Fragment ? jage::shaders::Stage::Fragment : jage::shaders::Stage::Compute;
        req.target = r::shader_target(*native);
        const jage::shaders::CompileResult res = jage::shaders::compile(req);
        JAGE_CHECK(res.ok);
        if (!res.ok) return;
        std::vector<r::ShaderBinding> bindings;
        for (const jage::shaders::Binding& b : res.bindings) {
            const r::BindingKind kind = b.kind == jage::shaders::BindingKind::ConstantBuffer ? r::BindingKind::ConstantBuffer : b.kind == jage::shaders::BindingKind::PushConstant ? r::BindingKind::PushConstants : r::BindingKind::StorageBuffer;
            bindings.push_back(r::ShaderBinding{b.name, kind, b.set, b.slot, b.size, b.writable, b.texture});
        }
        r::ShaderDesc sd;
        sd.stage = entries[i].stage;
        sd.code = res.code;
        sd.entry = entries[i].entry;
        sd.bindings = bindings;
        if (res.threadgroup.size() == 3) for (std::size_t k = 0; k < 3; ++k) sd.threadgroup[k] = res.threadgroup[k];
        sd.code_hash = res.key;
        sd.name = entries[i].file;
        objects[i] = native->create_shader(sd);
        JAGE_CHECK(objects[i] != nullptr);
        if (objects[i] == nullptr) return;
    }
    (void)refuse_and_make(*native, *objects[0], *objects[1], *objects[2]);
}

// Bug: the key held the shader's derivation key, so equal compiled shaders keyed apart and shaders without one keyed alike.
JAGE_TEST(archive, pipeline_keys_follow_the_compiled_code_and_not_the_derivation_key) {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    const std::uint8_t code_a[] = {1, 2, 3, 4, 5, 6, 7, 8}, code_b[] = {1, 2, 3, 4, 5, 6, 7, 9};
    const auto key_of = [&](std::span<const std::uint8_t> code, std::uint64_t derivation) {
        r::ShaderDesc sd;
        sd.stage = r::ShaderStage::Vertex;
        sd.code = code;
        sd.code_hash = derivation;
        std::unique_ptr<r::ShaderObject> vs = dev->create_shader(sd);
        r::GraphicsPipelineDesc gd;
        gd.vertex = vs.get();
        return vs != nullptr ? r::pipeline_key(gd) : 0;
    };
    const std::uint64_t a1 = key_of(code_a, 1), a2 = key_of(code_a, 2), a0 = key_of(code_a, 0), b0 = key_of(code_b, 0);
    std::printf("    same code, derivation keys 1 and 2: %016llx %016llx; codes a and b without one: %016llx %016llx\n", static_cast<unsigned long long>(a1),
                static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a0), static_cast<unsigned long long>(b0));
    JAGE_CHECK(a1 != 0 && a1 == a2 && a1 == a0 && a0 != b0);
}

JAGE_TEST(archive, a_d3d12_library_belongs_to_its_runtime_and_validation_mode) {
    using Runtime = r::d3d12_runtime::PipelineRuntime;
    const auto identity = [](const Runtime& runtime) {
        return r::pipeline_device_identity("d3d12", "WARP", runtime.driver_key("warp driver 0"));
    };
    const Runtime inbox_runtime{0, 10, 11, 12};
    Runtime shipped = inbox_runtime;
    shipped.sdk = r::d3d12_runtime::kSdkVersion;
    const jage::test::TempDir tmp("runtime-stamp");
    const auto& dir = tmp.path();
    const std::vector<std::uint8_t> bytes(64, 1);
    JAGE_CHECK(p::write_file(p::join(dir, "pipelines-5-0.bin"), bytes));
    JAGE_CHECK(p::write_text(p::join(dir, "pipelines-5-0.keys"), r::stamped_pipeline_keys(bytes, {7}, identity(shipped))));
    std::uint32_t ignored = 0;
    JAGE_CHECK(r::list_pipeline_archives(dir, ".bin", identity(inbox_runtime), ignored).empty() && ignored == 1);
    ignored = 0;
    JAGE_CHECK(r::list_pipeline_archives(dir, ".bin", identity(shipped), ignored).size() == 1 && ignored == 0);
    for (auto field : {&Runtime::loader, &Runtime::core, &Runtime::warp}) {
        Runtime updated = inbox_runtime;
        ++(updated.*field);
        JAGE_CHECK(identity(updated) != identity(inbox_runtime));
    }
    Runtime debug = inbox_runtime;
    debug.debug = true;
    JAGE_CHECK(identity(debug) != identity(inbox_runtime));
    Runtime gpu = debug;
    gpu.gpu_validation = true;
    JAGE_CHECK(identity(gpu) != identity(debug));
}

#if defined(_WIN32) && !defined(JAGE_RHI_VULKAN)
JAGE_TEST(archive, a_d3d12_device_skips_a_cli_library_and_reports_a_refused_blob_only_as_a_cache_miss) {
    if (!jage::test::require_native_backend("pipeline library", suite_desc().backend)) return;
    const jage::test::TempDir tmp("foreign-library", false);
    const auto& dir = tmp.path();
    p::ProcessResult first;
    JAGE_CHECK(reference_run(dir, "triangle", first) > 0 && cache_quiet(first));
    auto dd = suite_desc();
    dd.pipeline_cache_directory = dir;
    const auto before = r::validation_count_in_process();
    for (bool validation : {false, true}) {
        dd.validation = validation;
        auto dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        const auto stats = dev->pipeline_cache_stats();
        JAGE_CHECK(stats.archives == 0 && stats.ignored == 1);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == before.messages);
    p::ProcessResult again;
    JAGE_CHECK(reference_run(dir, "triangle", again) == 0 && cache_quiet(again));

    const jage::test::TempDir local("refused-library", false);
    dd.pipeline_cache_directory = local.path();
    {
        auto dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        for (const auto& c : r::reference_cases()) {
            if (std::string_view(c.name) != "triangle") continue;
            std::vector<std::uint8_t> image;
            std::string error;
            JAGE_CHECK(r::render_reference(*dev, c, image, error));
        }
        dev->pipeline_cache_flush();
        auto quiet = dd;
        quiet.validation = false;
        quiet.gpu_validation = false;
        auto peer = r::create_device(quiet);
        JAGE_CHECK(peer != nullptr);
        if (!peer) return;
        const auto stats = peer->pipeline_cache_stats();
        JAGE_CHECK(stats.archives == 1 && stats.ignored == 0);
    }
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(local.path(), files));
    std::string stamp;
    for (const auto& file : files) {
        if (file.name.ends_with(".keys")) JAGE_CHECK(p::read_text(p::join(local.path(), file.name), stamp));
    }
    const auto end = stamp.find('\n');
    JAGE_CHECK(end != std::string::npos && end >= 16);
    if (end == std::string::npos || end < 16) return;
    const auto identity = std::strtoull(stamp.c_str() + end - 16, nullptr, 16);
    const std::vector<std::uint8_t> invalid(256, 0xff);
    const auto bad = p::join(local.path(), "pipelines-0-42");
    JAGE_CHECK(p::write_file(bad + ".bin", invalid));
    JAGE_CHECK(p::write_text(bad + ".keys", r::stamped_pipeline_keys(invalid, {7}, identity)));
    {
        auto dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        const auto stats = dev->pipeline_cache_stats();
        JAGE_CHECK(stats.archives == 1 && stats.ignored == 1);
    }
    p::FileInfo info;
    JAGE_CHECK(!p::stat(bad + ".bin", info));
    JAGE_CHECK(r::validation_count_in_process().messages == before.messages);
}
#endif

// A key list counts only for the bytes and the device it was stamped with; an older format counts for none.
JAGE_TEST(archive, a_key_list_counts_only_for_its_archive_and_device) {
    const std::vector<std::uint8_t> bytes = {9, 8, 7, 6, 5};
    const std::unordered_set<std::uint64_t> keys = {0x11, 0x22};
    const std::uint64_t here = r::pipeline_device_identity("metal", "GPU A", "build 1"), other = r::pipeline_device_identity("metal", "GPU A", "build 2");
    const std::string text = r::stamped_pipeline_keys(bytes, keys, here);
    std::unordered_set<std::uint64_t> out;
    JAGE_CHECK(r::read_stamped_pipeline_keys(text, bytes, here, out) && out == keys);
    std::unordered_set<std::uint64_t> none;
    JAGE_CHECK(!r::read_stamped_pipeline_keys(text, bytes, other, none) && none.empty());
    std::vector<std::uint8_t> damaged = bytes;
    damaged[2] ^= 1;
    JAGE_CHECK(!r::read_stamped_pipeline_keys(text, damaged, here, none) && none.empty());
    JAGE_CHECK(!r::read_stamped_pipeline_keys("jage-pipeline-keys 1 5 0000000000000000\n0000000000000011\n", bytes, here, none) && none.empty());
    JAGE_CHECK(!r::read_stamped_pipeline_keys("jage-pipeline-keys 2 5\n", bytes, here, none) && !r::read_stamped_pipeline_keys("jage-pipeline-keys 2 ", bytes, here, none) && none.empty());
}

namespace {
constexpr std::uint64_t kTestIdentity = 0x571;
// An archive of `size` bytes with a key list stamped for it and kTestIdentity, last used at `modified_ns`.
void write_archive(const std::string& dir, const std::string& stem, std::size_t size, std::int64_t modified_ns, std::uint64_t identity = kTestIdentity) {
    const std::vector<std::uint8_t> bytes(size, 1);
    JAGE_CHECK(p::write_file(p::join(dir, stem + ".metallib"), bytes) && p::write_text(p::join(dir, stem + ".keys"), r::stamped_pipeline_keys(bytes, {size}, identity)));
    JAGE_CHECK(p::set_modified_time(p::join(dir, stem + ".metallib"), modified_ns));
}
std::string archives_in(const std::string& dir) {
    std::vector<p::FileInfo> files;
    (void)p::list_directory(dir, files);
    std::vector<std::string> names;
    for (const p::FileInfo& f : files) names.push_back(f.name);
    std::sort(names.begin(), names.end());
    std::string out;
    for (const std::string& n : names) out += n + " ";
    return out;
}
}  // namespace

// Bug: the folder kept the eight newest archives by when they were written, so one game's runs pushed out what every other game read.
JAGE_TEST(archive, the_shared_folder_keeps_the_archives_used_last_within_its_bounds) {
    const jage::test::TempDir tmp("pipeline-prune");
    const std::string& dir = tmp.path();
    const std::int64_t now = p::wall_ns(), hour = 3600LL * 1000000000LL;
    write_archive(dir, "pipelines-9-0", 100, now);
    for (int i = 0; i < 4; ++i) write_archive(dir, "pipelines-1-" + std::to_string(i), 100, now - (4 - i) * hour);
    r::touch_pipeline_archives(std::vector<std::string>{p::join(dir, "pipelines-1-0.metallib")});
    r::PipelineArchiveLimits limits;
    limits.count = 3;
    const std::uint32_t by_count = r::prune_pipeline_archives(dir, "pipelines-9-0", ".metallib", limits);
    const std::string after_count = archives_in(dir);
    limits.count = 32;
    limits.bytes = 250;
    const std::uint32_t by_size = r::prune_pipeline_archives(dir, "pipelines-9-0", ".metallib", limits);
    const std::string after_size = archives_in(dir);
    write_archive(dir, "pipelines-2-0", 100, now - 31LL * 24 * hour);
    const std::uint32_t by_age = r::prune_pipeline_archives(dir, "pipelines-9-0", ".metallib");
    std::printf("    by count %u: %s\n    by size %u: %s\n    by age %u: %s\n", by_count, after_count.c_str(), by_size, after_size.c_str(), by_age, archives_in(dir).c_str());
    JAGE_CHECK(by_count == 2 && after_count == "pipelines-1-0.keys pipelines-1-0.metallib pipelines-1-3.keys pipelines-1-3.metallib pipelines-9-0.keys pipelines-9-0.metallib ");
    JAGE_CHECK(by_size == 1 && after_size == "pipelines-1-0.keys pipelines-1-0.metallib pipelines-9-0.keys pipelines-9-0.metallib ");
    JAGE_CHECK(by_age == 1 && archives_in(dir) == after_size);
}

// Bug: the stem was pipelines-<pid>-<n> alone, so a process that got the pid of an earlier one replaced that one's archive with its own.
JAGE_TEST(archive, a_new_archive_takes_no_name_the_folder_already_holds) {
    const jage::test::TempDir tmp("pipeline-names");
    const std::string& dir = tmp.path();
    const std::string first = r::new_pipeline_archive_name(dir, ".metallib");
    const std::size_t dash = first.rfind('-');
    JAGE_CHECK(first.starts_with("pipelines-" + std::to_string(p::current_process_id()) + "-") && dash != std::string::npos);
    if (dash == std::string::npos) return;
    const std::string pid = first.substr(0, dash + 1);
    const unsigned long n = std::strtoul(first.c_str() + dash + 1, nullptr, 10);
    // what an earlier process of this pid left: an archive with its list, and a list whose archive is being replaced
    write_archive(dir, pid + std::to_string(n + 1), 64, p::wall_ns());
    JAGE_CHECK(p::write_text(p::join(dir, pid + std::to_string(n + 2) + ".keys"), "jage-pipeline-keys 2 0 0 0\n"));
    const std::string before = archives_in(dir);
    const std::string next = r::new_pipeline_archive_name(dir, ".metallib");
    std::printf("    %s, then past two taken names: %s\n", first.c_str(), next.c_str());
    JAGE_CHECK(next == pid + std::to_string(n + 3) && archives_in(dir) == before);
}

// Bug: a start read every pipelines-* entry whole before it looked at it: a pipe or a device stalled it, a link led out of the folder,
// and an oversized file or a folder of many cost the read and the hash each time.
JAGE_TEST(archive, a_start_reads_regular_archives_within_its_bounds_only) {
    const jage::test::TempDir tmp("pipeline-bounds");
    const std::string& dir = tmp.path();
    const std::int64_t now = p::wall_ns(), minute = 60LL * 1000000000LL;
    write_archive(dir, "pipelines-1-0", 100, now - 1 * minute);
    write_archive(dir, "pipelines-1-1", 100, now - 2 * minute);
    write_archive(dir, "pipelines-1-2", 150, now - 3 * minute);  // past the bytes of one start
    write_archive(dir, "pipelines-1-3", 40, now - 4 * minute);
    write_archive(dir, "pipelines-1-4", 10, now - 5 * minute);   // past the count
    write_archive(dir, "pipelines-2-0", 10, now, kTestIdentity + 1);  // another device's
    JAGE_CHECK(p::write_file(p::join(dir, "pipelines-3-0.metallib"), std::vector<std::uint8_t>(10, 1)));  // no key list
    write_archive(dir, "pipelines-4-0", 10, now);  // its key list past the list bound
    JAGE_CHECK(p::write_text(p::join(dir, "pipelines-4-0.keys"), std::string(static_cast<std::size_t>(r::kPipelineKeyListBytes) + 1, '\n')));
    write_archive(dir, "pipelines-5-0", 10, now);  // grown since its key list was stamped
    JAGE_CHECK(p::write_file(p::join(dir, "pipelines-5-0.metallib"), std::vector<std::uint8_t>(11, 1)));
    std::uint32_t expected_ignored = 6;
    const std::string outside_keys = r::stamped_pipeline_keys(std::vector<std::uint8_t>(10, 1), {10}, kTestIdentity);
#if !defined(_WIN32)
    // a link to an archive outside: not opened
    const jage::test::TempDir outside("pipeline-bounds-outside");
    write_archive(outside.path(), "pipelines-6-0", 10, now);
    JAGE_CHECK(p::create_symlink(p::join(outside.path(), "pipelines-6-0.metallib"), p::join(dir, "pipelines-6-0.metallib")));
    JAGE_CHECK(p::write_text(p::join(dir, "pipelines-6-0.keys"), outside_keys));
    expected_ignored += 1;
#endif
    // a pipe no writer ever opens: not opened
    if (p::fifos_available()) {
        JAGE_CHECK(p::make_fifo(p::join(dir, "pipelines-7-0.metallib")));
        JAGE_CHECK(p::write_text(p::join(dir, "pipelines-7-0.keys"), outside_keys));
        JAGE_CHECK(p::make_fifo(p::join(dir, "pipelines-8-0.keys")));
        JAGE_CHECK(p::write_file(p::join(dir, "pipelines-8-0.metallib"), std::vector<std::uint8_t>(10, 1)));
        expected_ignored += 2;
    } else {
        std::printf("    the platform has no named pipes (platform::fifos_available): the pipe entries are skipped\n");
    }
    r::PipelineArchiveLimits limits;
    limits.count = 3;
    limits.bytes = 300;
    std::uint32_t ignored = 0;
    const std::int64_t t0 = p::monotonic_ns();
    const std::vector<r::PipelineArchiveEntry> listed = r::list_pipeline_archives(dir, ".metallib", kTestIdentity, ignored, limits);
    std::string names;
    for (const r::PipelineArchiveEntry& e : listed) names += e.stem + " ";
    std::printf("    listed in %.2f ms: %s; %u ignored\n", static_cast<double>(p::monotonic_ns() - t0) * 1e-6, names.c_str(), ignored);
    JAGE_CHECK(names == "pipelines-1-0 pipelines-1-1 pipelines-1-3 " && ignored == expected_ignored);
    if (listed.size() != 3) return;
    JAGE_CHECK(listed[2].size == 40 && listed[2].keys == std::unordered_set<std::uint64_t>{40});
    JAGE_CHECK(r::pipeline_archive_matches(listed[2], std::vector<std::uint8_t>(40, 1)) && !r::pipeline_archive_matches(listed[2], std::vector<std::uint8_t>(40, 2)) &&
               !r::pipeline_archive_matches(listed[2], std::vector<std::uint8_t>(41, 1)));
}

// A device counts its hits and misses, marks the archive it used, and compiles and stores again what a damaged archive held.
JAGE_TEST(archive, a_device_counts_its_hits_and_misses_and_marks_the_archives_it_used) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    std::string validation;
    if (p::get_env("MTL_SHADER_VALIDATION", validation) && validation == "1") { std::printf("    MTL_SHADER_VALIDATION is 1, no binary archive: skipped\n"); return; }
    const jage::test::TempDir tmp("pipeline-counts", false);
    const std::string& dir = tmp.path();
    const auto render = [](r::Device& dev, std::string_view name) {
        for (const r::ReferenceCase& c : r::reference_cases()) {
            if (std::string_view(c.name) != name) continue;
            std::vector<std::uint8_t> out;
            std::string error;
            const bool ok = r::render_reference(dev, c, out, error);
            if (!ok) std::printf("    %s: %s\n", std::string(c.name).c_str(), error.c_str());
            return ok;
        }
        return false;
    };
    const auto line = [](const char* who, const r::PipelineCacheStats& s) {
        std::printf("    %s: %u archives, %u ignored, %u keys, %u hits, %u misses, %u stored\n", who, s.archives, s.ignored, s.keys, s.hits, s.misses, s.stored);
    };
    r::DeviceDesc dd = suite_desc();
    dd.pipeline_cache_directory = dir;
    std::string stored_in;
    std::uint32_t made = 0;
    {
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return;
        JAGE_CHECK(render(*dev, "triangle") && render(*dev, "depth"));
        stored_in = dev->pipeline_cache_directory();
        dev->pipeline_cache_flush();
        const r::PipelineCacheStats s = dev->pipeline_cache_stats();
        line("first device", s);
        made = s.misses;
        JAGE_CHECK(s.archives == 0 && s.hits == 0 && s.misses >= 2 && s.stored == s.misses);
    }
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(stored_in, files));
    std::string archive;
    for (const p::FileInfo& f : files) if (r::is_pipeline_archive(f.name, ".metallib") || r::is_pipeline_archive(f.name, ".bin")) archive = p::join(stored_in, f.name);
    JAGE_CHECK(!archive.empty());
    if (archive.empty()) return;
    const std::int64_t old = p::wall_ns() - 48LL * 3600 * 1000000000LL;
    JAGE_CHECK(p::set_modified_time(archive, old));
    {
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return;
        JAGE_CHECK(render(*dev, "triangle") && render(*dev, "depth") && render(*dev, "blend"));
        const r::PipelineCacheStats s = dev->pipeline_cache_stats();
        line("second device", s);
        JAGE_CHECK(s.archives == 1 && s.ignored == 0 && s.keys == made && s.hits == made && s.misses >= 1);
    }
    p::FileInfo info;
    JAGE_CHECK(p::stat(archive, info) && info.modified_ns > old + 3600LL * 1000000000LL);
    // the second device's own archive goes, the first one's is damaged at its size: ignored, its pipelines compiled and stored again
    files.clear();
    JAGE_CHECK(p::list_directory(stored_in, files));
    for (const p::FileInfo& f : files) if (p::join(stored_in, f.name) != archive && (r::is_pipeline_archive(f.name, ".metallib") || r::is_pipeline_archive(f.name, ".bin"))) JAGE_CHECK(p::remove_file(p::join(stored_in, f.name)));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(archive, bytes) && !bytes.empty());
    if (bytes.empty()) return;
    bytes[bytes.size() / 2] ^= 0xff;
    JAGE_CHECK(p::write_file(archive, bytes));
    {
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return;
        JAGE_CHECK(render(*dev, "triangle") && render(*dev, "depth"));
        dev->pipeline_cache_flush();
        const r::PipelineCacheStats s = dev->pipeline_cache_stats();
        line("damaged archive", s);
        JAGE_CHECK(s.archives == 0 && s.ignored == 1 && s.hits == 0 && s.misses == made && s.stored == made);
    }
}

// Bug: D3D12 loaded a cached pipeline under the lock its indirect draws took, so play's frames waited for the replay beside them.
JAGE_TEST(archive, a_frame_does_not_wait_for_a_pipeline_the_replay_makes) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    if (suite_desc().backend == r::Backend::Gles) {
        std::printf("    the GL device makes its pipelines on its context's thread: skipped\n");
        return;
    }
    const jage::test::TempDir dir_tmp("pipeline-replay-beside", false);
    r::DeviceDesc dd = suite_desc();
    dd.pipeline_cache_directory = dir_tmp.path();
    const auto render = [](r::Device& dev, std::string_view name, std::string& error) {
        for (const r::ReferenceCase& c : r::reference_cases()) {
            std::vector<std::uint8_t> out;
            if (std::string_view(c.name) == name) return r::render_reference(dev, c, out, error);
        }
        error = "no reference case " + std::string(name);
        return false;
    };
    std::string error;
    {
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr && render(*dev, "depth", error));
        if (dev != nullptr) dev->pipeline_cache_flush();
    }
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    // the replay: a cached pipeline the frame never makes, held inside its driver make
    r::pipeline_faults::hold_next_make();
    std::atomic<bool> replayed{false}, drawn{false};
    bool replay_ok = false, frame_ok = false;
    std::string replay_error, frame_error;
    jage::test::Thread replay([&] { replay_ok = render(*dev, "depth", replay_error); replayed.store(true); });
    const auto waited = [](const std::atomic<bool>& done, const auto& until, std::int64_t seconds) {
        const std::int64_t end = p::monotonic_ns() + seconds * 1000000000LL;
        while (!done.load() && !until() && p::monotonic_ns() < end) p::sleep_ns(5000000);
    };
    waited(replayed, [] { return r::pipeline_faults::make_held(); }, 60);
    const bool held = r::pipeline_faults::make_held();
    // the frame: a pipeline of its own, plain and counted indirect draws, a submit and its readback
    const std::int64_t frame_start = p::monotonic_ns();
    jage::test::Thread frame([&] {
        std::vector<std::uint8_t> counted, direct;
        frame_ok = dev->capabilities().draw_count ? r::draw_count_images(*dev, counted, direct, frame_error) : render(*dev, "triangle", frame_error);
        drawn.store(true);
    });
    waited(drawn, [] { return false; }, 60);
    const bool drawn_while_held = drawn.load() && r::pipeline_faults::make_held();
    const double frame_ms = static_cast<double>(p::monotonic_ns() - frame_start) / 1e6;
    r::pipeline_faults::release_held_make();
    frame.join();
    replay.join();
    std::printf("    replay held in its make: %s; the frame %s in %.1f ms while it was held\n", held ? "yes" : "no", drawn_while_held ? "drawn" : "not drawn", frame_ms);
    if (!frame_error.empty()) std::printf("    frame: %s\n", frame_error.c_str());
    if (!replay_error.empty()) std::printf("    replay: %s\n", replay_error.c_str());
    JAGE_CHECK(error.empty() && held && drawn_while_held && frame_ok && replay_ok);
    dev.reset();
    (void)p::remove_directory(dir_tmp.path());
}

// Bug: Metal wrote the cache under the lock every create takes, so a pipeline play asked for stood until the whole archive was on the disk.
JAGE_TEST(archive, a_pipeline_is_made_while_the_cache_is_being_stored) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    if (suite_desc().backend == r::Backend::Gles) {
        std::printf("    the GL device makes its pipelines on its context's thread: skipped\n");
        return;
    }
    const jage::test::TempDir dir_tmp("pipeline-store-beside", false);
    r::DeviceDesc dd = suite_desc();
    dd.pipeline_cache_directory = dir_tmp.path();
    const auto render = [](r::Device& dev, std::string_view name, std::string& error) {
        for (const r::ReferenceCase& c : r::reference_cases()) {
            std::vector<std::uint8_t> out;
            if (std::string_view(c.name) == name) return r::render_reference(dev, c, out, error);
        }
        error = "no reference case " + std::string(name);
        return false;
    };
    std::string error;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    JAGE_CHECK(render(*dev, "depth", error));
    r::pipeline_faults::hold_next_store();
    std::atomic<bool> stored{false}, drawn{false};
    bool frame_ok = false;
    std::string frame_error;
    jage::test::Thread store([&] { dev->pipeline_cache_flush(); stored.store(true); });
    for (const jage::test::HangDeadline deadline; !stored.load() && !r::pipeline_faults::store_held() && deadline.open();) p::sleep_ns(5000000);
    const bool held = r::pipeline_faults::store_held();
    // the frame: a pipeline the cache lacks, and the one that is being written once more
    jage::test::Thread frame([&] {
        frame_ok = render(*dev, "triangle", frame_error) && render(*dev, "depth", frame_error);
        drawn.store(true);
    });
    for (const jage::test::HangDeadline deadline; !drawn.load() && deadline.open();) p::sleep_ns(5000000);
    const bool drawn_while_held = drawn.load() && r::pipeline_faults::store_held();
    r::pipeline_faults::release_held_store();
    frame.join();
    store.join();
    std::printf("    store held in its write: %s; the frame %s while it was held%s%s\n", held ? "yes" : "no", drawn_while_held ? "drawn" : "not drawn", frame_error.empty() ? "" : ": ", frame_error.c_str());
    JAGE_CHECK(error.empty() && held && drawn_while_held && frame_ok);
    // what was made meanwhile is stored too, each pipeline once
    dev->pipeline_cache_flush();
    const r::PipelineCacheStats first = dev->pipeline_cache_stats();
    dev.reset();
    dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    JAGE_CHECK(render(*dev, "triangle", error) && render(*dev, "depth", error));
    const r::PipelineCacheStats second = dev->pipeline_cache_stats();
    std::printf("    first device %u misses, %u stored; second %u hits, %u misses\n", first.misses, first.stored, second.hits, second.misses);
    JAGE_CHECK(first.misses == 2 && first.stored == 2 && second.hits == 2 && second.misses == 0);
}

// Bug: a Metal queue let 64 command buffers live and a list kept its buffer until it began again, so a frame that recorded more than
// 64 passes of one queue before submitting them waited in begin forever; 300 lists record a copy each before one submit, two frames over.
JAGE_TEST(lists, hundreds_record_before_one_submit) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    std::unique_ptr<r::Device> dev = r::create_device(suite_desc());
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    constexpr std::uint32_t kLists = 300;
    r::BufferDesc up;
    up.size = kLists * 4;
    up.memory = r::MemoryKind::Upload;
    up.usage = r::BufferUsage::CopySource;
    r::BufferDesc down = up;
    down.memory = r::MemoryKind::Readback;
    down.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle src = dev->create_buffer(up), dst = dev->create_buffer(down);
    std::vector<r::CommandList*> lists;
    for (std::uint32_t i = 0; i < kLists; ++i) lists.push_back(dev->create_command_list(r::QueueType::Graphics, "many"));
    bool copied = true;
    for (std::uint32_t frame = 0; frame < 2; ++frame) {
        auto* in = static_cast<std::uint32_t*>(dev->map(src));
        for (std::uint32_t i = 0; i < kLists && in != nullptr; ++i) in[i] = frame * 1000 + i;
        dev->unmap(src);
        for (std::uint32_t i = 0; i < kLists; ++i) {
            lists[i]->begin();
            lists[i]->copy_buffer(src, i * 4, dst, i * 4, 4);
            lists[i]->end();
        }
        dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
        const auto* out = static_cast<const std::uint32_t*>(dev->map(dst));
        for (std::uint32_t i = 0; i < kLists; ++i) copied = copied && out != nullptr && out[i] == frame * 1000 + i;
        dev->unmap(dst);
    }
    std::printf("    %u lists recorded before one submit, two frames: %s\n", kLists, copied ? "every copy landed" : "a copy is missing");
    JAGE_CHECK(copied);
    for (r::CommandList* l : lists) dev->destroy_command_list(l);
    dev->destroy(src);
    dev->destroy(dst);
}

namespace {

// Runs `work` on a new device and returns what the GPU counted of it; a failure that names the GPU's own recovery (a hang that other work on a
// shared GPU caused) runs the work once more (jage/test/gpu.hpp), a second failure or one of another kind fails.
template <class Work>
void expect_clean_gpu(Work&& work) {
    jage::test::expect_clean_gpu([&] {
        jage::test::GpuRun run;
        std::unique_ptr<r::Device> dev = r::create_device(suite_desc());
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return run;
        work(*dev);
        dev->wait_idle();
        run.errors = dev->gpu_errors();
        run.recovery = dev->gpu_recovery_errors();
        return run;
    });
}

}  // namespace

// destroy_command_list never waits for the GPU (manual 08, "Teardown under GPU work"): a list whose queue waits for a compute value nobody
// signalled yet is destroyed at once on another thread; D3D12 retires it and frees it at the frame start after the GPU ran it.
JAGE_TEST(lists, a_list_destroyed_while_its_queue_waits_returns_at_once_and_is_freed_after_its_frame) {
    r::DeviceDesc null_desc;
    null_desc.backend = r::Backend::Null;
    null_desc.prefer_native = false;
    std::vector<std::unique_ptr<r::Device>> devices;
    devices.push_back(r::create_device(null_desc));
    if (std::unique_ptr<r::Device> nat = jage::test::create_native_device(suite_desc(), "native device queue checks")) devices.push_back(std::move(nat));
    for (const std::unique_ptr<r::Device>& dev : devices) {
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) continue;
        const r::Backend backend = dev->capabilities().backend;
        const std::string name(r::backend_name(backend));
        if (backend == r::Backend::Vulkan) { std::printf("    vulkan: a list waits on its last fence when it is destroyed (manual 08, \"Vulkan\"): skipped\n"); continue; }
        if (backend == r::Backend::Gles) { std::printf("    gles: one GL thread replays every queue in submit order and takes no cross-queue wait (manual 08, \"OpenGL ES device\"): skipped\n"); continue; }
        dev->begin_frame();
        r::CommandList* list = dev->create_command_list(r::QueueType::Graphics, "held");
        list->begin();
        list->end();
        const std::uint64_t awaited = dev->completed_value(r::QueueType::Compute) + 1;
        dev->queue_wait(r::QueueType::Graphics, r::QueueType::Compute, awaited);
        r::CommandList* const lists[] = {list};
        const std::uint64_t value = dev->submit(r::QueueType::Graphics, lists);
        const std::uint64_t deferred_before = dev->frame_stats().deferred_destroys;
        std::atomic<bool> returned{false};
        const auto start = std::chrono::steady_clock::now();
        std::thread destroyer([&] {
            dev->destroy_command_list(list);
            returned.store(true, std::memory_order_release);
        });
        while (!returned.load(std::memory_order_acquire) && std::chrono::steady_clock::now() - start < std::chrono::seconds(5)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const bool at_once = returned.load(std::memory_order_acquire);
        const bool held = dev->completed_value(r::QueueType::Graphics) < value;
        const std::uint64_t deferred = dev->frame_stats().deferred_destroys - deferred_before;
        const std::uint32_t retired = dev->timeline_objects().retired_command_lists;
        const std::uint64_t signalled = dev->submit(r::QueueType::Compute, {});
        destroyer.join();
        dev->wait_idle();
        dev->end_frame();
        dev->begin_frame();
        const std::uint32_t retired_after = dev->timeline_objects().retired_command_lists;
        dev->end_frame();
        std::printf("    %s: destroy %s, graphics %s, %llu deferred, %u retired, %u after the compute signal and a frame\n", name.c_str(), at_once ? "returned" : "still waiting after 5 s",
                    held ? "still waiting" : "done", static_cast<unsigned long long>(deferred), retired, retired_after);
        const std::uint64_t retires = backend == r::Backend::D3D12 ? 1 : 0;
        JAGE_CHECK(at_once && signalled == awaited);
        JAGE_CHECK(held == (backend != r::Backend::Null));
        JAGE_CHECK(deferred == retires && retired == retires && retired_after == 0);
    }
}

// The GPU counts the command buffers it failed (each also reports an rhi error): work that ran clean on two queues leaves the count at zero.
JAGE_TEST(lists, clean_work_leaves_the_gpu_error_count_at_zero) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    expect_clean_gpu([](r::Device& dev) {
        r::BufferDesc up;
        up.size = 64;
        up.memory = r::MemoryKind::Upload;
        up.usage = r::BufferUsage::CopySource;
        r::BufferDesc down = up;
        down.memory = r::MemoryKind::Readback;
        down.usage = r::BufferUsage::CopyDest;
        const r::BufferHandle src = dev.create_buffer(up), dst = dev.create_buffer(down);
        for (const r::QueueType queue : {r::QueueType::Graphics, r::QueueType::Copy}) {
            r::CommandList* list = dev.create_command_list(queue, "clean");
            list->begin();
            list->copy_buffer(src, 0, dst, 0, 64);
            list->end();
            r::CommandList* const lists[] = {list};
            dev.wait(queue, dev.submit(queue, lists));
            dev.destroy_command_list(list);
        }
        dev.wait_idle();
        dev.destroy(src);
        dev.destroy(dst);
    });
}

// An innocent victim or a hang without a faulted encoder is the GPU's recovery; a hang whose own encoder faulted, an invalid resource, a page fault or no buffer at all is the work's own.
JAGE_TEST(lists, a_failure_of_the_gpus_own_recovery_is_told_from_the_works_own) {
    JAGE_CHECK(r::names_gpu_recovery("command buffer clean failed: code 3, Caused GPU Hang Error (0000000b:kIOGPUCommandBufferCallbackErrorHang)"));
    JAGE_CHECK(r::names_gpu_recovery("Caused GPU Timeout Error (00000002:kIOGPUCommandBufferCallbackErrorTimeout)"));
    JAGE_CHECK(r::names_gpu_recovery("Discarded (victim of GPU error/recovery) (00000005:kIOGPUCommandBufferCallbackErrorInnocentVictim)"));
    JAGE_CHECK(r::names_gpu_recovery("Impacting Interactivity (00000008:kIOGPUCommandBufferCallbackErrorImpactingInteractivity)"));
    JAGE_CHECK(!r::names_gpu_recovery("command buffer ordering failed: code 2, Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang); encoder slow faulted"));
    JAGE_CHECK(!r::names_gpu_recovery("command buffer ordering failed: code 2, Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang); encoder slow affected"));
    JAGE_CHECK(!r::names_gpu_recovery("command buffer bake failed: code 2, Caused GPU Timeout Error (00000002:kIOGPUCommandBufferCallbackErrorTimeout); encoder bake-pass faulted"));
    JAGE_CHECK(!r::names_gpu_recovery("command buffer frame failed: code 8, Impacting Interactivity (00000008:kIOGPUCommandBufferCallbackErrorImpactingInteractivity); encoder heavy-pass faulted"));
    JAGE_CHECK(r::names_gpu_recovery("command buffer bake failed: code 2, Caused GPU Timeout Error (00000002:kIOGPUCommandBufferCallbackErrorTimeout); encoder bake-pass affected"));
    JAGE_CHECK(r::names_gpu_recovery("command buffer frame failed: code 8, Impacting Interactivity (00000008:kIOGPUCommandBufferCallbackErrorImpactingInteractivity); encoder frame-pass affected"));
    JAGE_CHECK(!r::names_gpu_recovery("command buffer clean failed: code 9, Invalid Resource (00000009:kIOGPUCommandBufferCallbackErrorInvalidResource)"));
    JAGE_CHECK(!r::names_gpu_recovery("command buffer clean failed: code 3, Page Fault (kIOGPUCommandBufferCallbackErrorPageFault)"));
    JAGE_CHECK(!r::names_gpu_recovery("Ignored (for causing prior/excessive GPU errors) (kIOGPUCommandBufferCallbackErrorBlacklisted)"));
    JAGE_CHECK(!r::names_gpu_recovery("command buffer submit failed: code 0, Metal returned no command buffer on the graphics queue: the submit was refused"));
    JAGE_CHECK(!r::names_gpu_recovery(""));

    // 1. Faulted encoder on Hang, Timeout and ImpactingInteractivity: own-encoder failure.
    r::CommandBufferFailure own_hang;
    own_hang.label = "bake-list";
    own_hang.code = 2;
    own_hang.description = "Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang)";
    own_hang.encoders = {{"bake-pass", "faulted"}};
    JAGE_CHECK(r::is_own_encoder_hang(own_hang) && !r::is_gpu_recovery(own_hang));
    const std::string own_text = r::describe_failure(own_hang);
    JAGE_CHECK(own_text.find("encoder bake-pass") != std::string::npos);
    JAGE_CHECK(own_text.find("ran too long without a point to switch away") != std::string::npos);
    JAGE_CHECK(own_text.find("in a tile or thread group; split its work across passes or thread groups") != std::string::npos);
    JAGE_CHECK(own_text.find("passes or draws") == std::string::npos);
    JAGE_CHECK(!r::names_gpu_recovery(own_text));

    r::CommandBufferFailure faulted_timeout;
    faulted_timeout.label = "timeout-list";
    faulted_timeout.code = 2;
    faulted_timeout.description = "Caused GPU Timeout Error (00000002:kIOGPUCommandBufferCallbackErrorTimeout)";
    faulted_timeout.encoders = {{"bake-pass", "faulted"}};
    JAGE_CHECK(r::is_own_encoder_hang(faulted_timeout) && !r::is_gpu_recovery(faulted_timeout));
    JAGE_CHECK(r::describe_failure(faulted_timeout).find("encoder bake-pass ran too long") != std::string::npos);
    JAGE_CHECK(!r::names_gpu_recovery(r::describe_failure(faulted_timeout)));

    r::CommandBufferFailure faulted_interactivity;
    faulted_interactivity.label = "frame-list";
    faulted_interactivity.code = 8;
    faulted_interactivity.description = "Impacting Interactivity (00000008:kIOGPUCommandBufferCallbackErrorImpactingInteractivity)";
    faulted_interactivity.encoders = {{"heavy-pass", "faulted"}};
    JAGE_CHECK(r::is_own_encoder_hang(faulted_interactivity) && !r::is_gpu_recovery(faulted_interactivity));
    JAGE_CHECK(r::describe_failure(faulted_interactivity).find("encoder heavy-pass ran too long") != std::string::npos);
    JAGE_CHECK(!r::names_gpu_recovery(r::describe_failure(faulted_interactivity)));

    // 2. Affected encoder on Hang: own-encoder failure.
    r::CommandBufferFailure affected_hang = own_hang;
    affected_hang.encoders = {{"bake-pass", "affected"}};
    JAGE_CHECK(r::is_own_encoder_hang(affected_hang) && !r::is_gpu_recovery(affected_hang));
    const std::string affected_hang_text = r::describe_failure(affected_hang);
    JAGE_CHECK(affected_hang_text.find("encoder bake-pass was on the GPU when it hung") != std::string::npos);
    JAGE_CHECK(affected_hang_text.find("or another process hung the GPU") != std::string::npos);
    JAGE_CHECK(affected_hang_text.find("an own hang repeats alone on an idle GPU and names its encoder faulted") != std::string::npos);
    JAGE_CHECK(affected_hang_text.find("split its work") == std::string::npos);
    // a faulted encoder beside affected ones keeps the faulted wording and names only itself; several affected ones read as a plural
    r::CommandBufferFailure mixed_hang = own_hang;
    mixed_hang.encoders = {{"early-pass", "affected"}, {"bake-pass", "faulted"}};
    const std::string mixed_text = r::describe_failure(mixed_hang);
    JAGE_CHECK(r::is_own_encoder_hang(mixed_hang) && mixed_text.find("encoder bake-pass ran too long") != std::string::npos);
    JAGE_CHECK(mixed_text.find("split its work across passes or thread groups") != std::string::npos && mixed_text.find("another process") == std::string::npos);
    r::CommandBufferFailure two_affected = own_hang;
    two_affected.encoders = {{"first-pass", "affected"}, {"second-pass", "affected"}};
    JAGE_CHECK(r::describe_failure(two_affected).find("encoders first-pass, second-pass were on the GPU when it hung") != std::string::npos);
    JAGE_CHECK(!r::names_gpu_recovery(r::describe_failure(affected_hang)));

    // 3. Affected encoder only on Timeout or ImpactingInteractivity: stays GPU recovery.
    r::CommandBufferFailure affected_timeout = faulted_timeout;
    affected_timeout.encoders = {{"bake-pass", "affected"}};
    JAGE_CHECK(!r::is_own_encoder_hang(affected_timeout) && r::is_gpu_recovery(affected_timeout));
    const std::string affected_timeout_text = r::describe_failure(affected_timeout);
    JAGE_CHECK(affected_timeout_text.find("ran too long") == std::string::npos && r::names_gpu_recovery(affected_timeout_text));

    r::CommandBufferFailure affected_interactivity = faulted_interactivity;
    affected_interactivity.encoders = {{"heavy-pass", "affected"}};
    JAGE_CHECK(!r::is_own_encoder_hang(affected_interactivity) && r::is_gpu_recovery(affected_interactivity));
    const std::string affected_interactivity_text = r::describe_failure(affected_interactivity);
    JAGE_CHECK(affected_interactivity_text.find("ran too long") == std::string::npos && r::names_gpu_recovery(affected_interactivity_text));

    // 4. Innocent victim (even with affected or faulted encoder) and Hang with only pending/no encoders stay GPU recovery.
    r::CommandBufferFailure victim;
    victim.label = "follow-list";
    victim.code = 1;
    victim.description = "Discarded (victim of GPU error/recovery) (00000005:kIOGPUCommandBufferCallbackErrorInnocentVictim)";
    victim.encoders = {{"follow-pass", "affected"}};
    JAGE_CHECK(!r::is_own_encoder_hang(victim) && r::is_gpu_recovery(victim));
    const std::string victim_text = r::describe_failure(victim);
    JAGE_CHECK(victim_text == "command buffer follow-list failed: code 1, Discarded (victim of GPU error/recovery) (00000005:kIOGPUCommandBufferCallbackErrorInnocentVictim); encoder follow-pass affected");
    JAGE_CHECK(r::names_gpu_recovery(victim_text));

    r::CommandBufferFailure foreign_hang;
    foreign_hang.label = "other-list";
    foreign_hang.code = 2;
    foreign_hang.description = "Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang)";
    foreign_hang.encoders = {{"other-pass", "pending"}};
    JAGE_CHECK(!r::is_own_encoder_hang(foreign_hang) && r::is_gpu_recovery(foreign_hang));
    JAGE_CHECK(r::names_gpu_recovery(r::describe_failure(foreign_hang)));

    // 5. GpuFailureLog counts recovery vs non-recovery, and only a clean buffer committed after a failure clears the clean point.
    r::GpuFailureLog log;
    const std::uint64_t earlier = log.next_seq();
    (void)log.record(own_hang);
    (void)log.record(affected_hang);
    (void)log.record(faulted_timeout);
    (void)log.record(faulted_interactivity);
    (void)log.record(affected_timeout);
    (void)log.record(affected_interactivity);
    (void)log.record(victim);
    (void)log.record(foreign_hang);
    JAGE_CHECK(log.failures() == 8 && log.recovery_failures() == 4 && log.non_recovery_failures() == 4 && log.has_non_recovery_since_clean());
    log.record_completion(earlier);  // committed before the failures: does not clear them
    JAGE_CHECK(log.has_non_recovery_since_clean());
    log.record_completion(log.next_seq());  // committed after: establishes a new clean point
    JAGE_CHECK(!log.has_non_recovery_since_clean() && log.non_recovery_failures() == 4);
    (void)log.record(victim);
    JAGE_CHECK(!log.has_non_recovery_since_clean() && log.recovery_failures() == 5);
}

namespace {

// Lists that each copy `bytes` from one buffer to another; `submit` records and submits all of them.
class CopyBurst {
public:
    CopyBurst(r::Device& dev, std::uint32_t count, std::uint64_t bytes) : dev_(dev), bytes_(bytes) {
        r::BufferDesc up;
        up.size = bytes;
        up.memory = r::MemoryKind::Upload;
        up.usage = r::BufferUsage::CopySource;
        r::BufferDesc down = up;
        down.memory = r::MemoryKind::Readback;
        down.usage = r::BufferUsage::CopyDest;
        src_ = dev.create_buffer(up);
        dst_ = dev.create_buffer(down);
        for (std::uint32_t i = 0; i < count; ++i) lists_.push_back(dev.create_command_list(r::QueueType::Graphics, "burst"));
    }
    std::uint64_t submit() {
        const r::BufferBarrier after_the_last_copy[] = {{dst_, r::ResourceState::Common, r::ResourceState::CopyDest}};
        for (r::CommandList* l : lists_) {
            l->begin();
            l->barrier({}, after_the_last_copy);
            l->copy_buffer(src_, 0, dst_, 0, bytes_);
            l->end();
        }
        return dev_.submit(r::QueueType::Graphics, lists_);
    }
    void destroy() {
        for (r::CommandList* l : lists_) dev_.destroy_command_list(l);
        dev_.destroy(src_);
        dev_.destroy(dst_);
    }

private:
    r::Device& dev_;
    std::uint64_t bytes_;
    r::BufferHandle src_, dst_;
    std::vector<r::CommandList*> lists_;
};

}  // namespace

// The completion handlers of a burst of buffers run on Metal's threads while this one goes on: under thread sanitizer a handler that captured the device's log reported a data race.
JAGE_TEST(completions, a_burst_of_command_buffers_counts_clean) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    expect_clean_gpu([](r::Device& dev) {
        CopyBurst burst(dev, 120, 64);
        for (std::uint32_t round = 0; round < 3; ++round) (void)burst.submit();
        dev.wait_idle();
        burst.destroy();
    });
}

// Each buffer's handler adds its GPU run to its frame's span on Metal's threads while this one submits the next frames; once idle every frame has its span.
JAGE_TEST(completions, every_frame_of_a_burst_has_its_gpu_span_once_the_device_is_idle) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    expect_clean_gpu([](r::Device& dev) {
        if (!dev.capabilities().frame_gpu_span) { std::printf("    no frame GPU span on this backend\n"); return; }
        r::FrameGpuSpanScope span_scope(dev);
        CopyBurst burst(dev, 60, 1u << 20);
        std::vector<std::uint64_t> frames;
        for (std::uint32_t round = 0; round < 8; ++round) {
            dev.begin_frame();
            frames.push_back(dev.frame_index());
            (void)burst.submit();
        }
        dev.wait_idle();
        std::uint32_t answered = 0;
        for (const std::uint64_t f : frames) { std::uint64_t ns = 0; if (dev.frame_gpu_span(f, ns) && ns > 0) ++answered; }
        std::printf("    %u of %zu frames of 60 buffers answer their GPU span after wait_idle\n", answered, frames.size());
        JAGE_CHECK(answered == frames.size());
        burst.destroy();
    });
}

namespace {

// A device with 120 big copies queued on its GPU is destroyed at once; returns how many handlers ran after it was gone, 0 when the GPU finished first.
std::uint64_t handlers_after_destroying_under_a_burst() {
    std::unique_ptr<r::Device> dev = r::create_device(suite_desc());
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return 0;
    CopyBurst burst(*dev, 120, 128u << 20);
    (void)burst.submit();
    burst.destroy();
    const std::uint64_t before = r::orphaned_completions();
    dev.reset();
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (r::orphaned_completions() == before && std::chrono::steady_clock::now() < limit) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    std::uint64_t seen = r::orphaned_completions();
    for (std::uint32_t stable = 0; stable < 10 && std::chrono::steady_clock::now() < limit; ++stable) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (r::orphaned_completions() != seen) { seen = r::orphaned_completions(); stable = 0; }
    }
    return seen - before;
}

}  // namespace

// A Metal device destroyed with its last burst still on the GPU: the handlers that run afterwards find no log and count themselves as orphans. A loaded machine can
// let the GPU finish before the destructor runs, so the burst is tried up to five times.
JAGE_TEST(completions, a_device_destroyed_under_a_burst_leaves_its_handlers_orphaned) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    {
        std::unique_ptr<r::Device> probe = r::create_device(suite_desc());
        if (probe == nullptr || probe->capabilities().backend != r::Backend::Metal) { std::printf("    not Metal: only its handlers look a log up\n"); return; }
    }
    std::uint64_t orphans = 0;
    for (std::uint32_t attempt = 1; attempt <= 5 && orphans == 0; ++attempt) {
        orphans = handlers_after_destroying_under_a_burst();
        std::printf("    attempt %u: %llu handlers ran after the device was gone\n", attempt, static_cast<unsigned long long>(orphans));
    }
    JAGE_CHECK(orphans > 0);
}

namespace {

// one entry of rhi/ordering.slang
struct OrderingShader {
    std::unique_ptr<r::ShaderObject> object;
    std::vector<r::ShaderBinding> bindings;
    std::uint32_t data_slot = 0;
};

bool compile_ordering(r::Device& dev, const char* entry, r::ShaderStage stage, OrderingShader& out) {
    const std::string rhi_lib = p::join(jage::shaders::engine_library_path(), "rhi");
    jage::shaders::CompileRequest req;
    req.source_path = p::join(rhi_lib, "ordering.slang");
    req.search_paths.push_back(rhi_lib);
    req.entry = entry;
    req.stage = stage == r::ShaderStage::Vertex ? jage::shaders::Stage::Vertex : stage == r::ShaderStage::Fragment ? jage::shaders::Stage::Fragment : jage::shaders::Stage::Compute;
    req.target = r::shader_target(dev);
    const jage::shaders::CompileResult res = jage::shaders::compile(req);
    if (!res.ok) { std::printf("    ordering.slang %s: %s\n", entry, res.diagnostics.c_str()); return false; }
    for (const jage::shaders::Binding& b : res.bindings) {
        const r::BindingKind kind = b.kind == jage::shaders::BindingKind::ConstantBuffer ? r::BindingKind::ConstantBuffer : b.kind == jage::shaders::BindingKind::PushConstant ? r::BindingKind::PushConstants : r::BindingKind::StorageBuffer;
        out.bindings.push_back(r::ShaderBinding{b.name, kind, b.set, b.slot, b.size, b.writable, b.texture});
        if (b.name == "gData") out.data_slot = b.slot;
    }
    r::ShaderDesc sd;
    sd.stage = stage;
    sd.code = res.code;
    sd.entry = entry;
    sd.bindings = out.bindings;
    if (res.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) sd.threadgroup[i] = res.threadgroup[static_cast<std::size_t>(i)];
    sd.code_hash = res.key;
    sd.name = "ordering.slang";
    out.object = dev.create_shader(sd);
    return out.object != nullptr;
}

}  // namespace

// Bug: the GPU begins a frame's compute work while it still draws the frame before, and each of the two counted the time they ran in at once: the times of the
// frames added up to far more than the time that passed. Every camera computes beside the frame before, then draws.
JAGE_TEST(completions, the_frames_gpu_times_add_up_to_no_more_than_the_time_that_passed) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    expect_clean_gpu([](r::Device& dev) {
        if (!dev.capabilities().frame_gpu_span) { std::printf("    no frame GPU span on this backend\n"); return; }
        OrderingShader vs, fs, cs;
        JAGE_CHECK(compile_ordering(dev, "vsSlow", r::ShaderStage::Vertex, vs) && compile_ordering(dev, "fsSlowPixel", r::ShaderStage::Fragment, fs) && compile_ordering(dev, "csSlow", r::ShaderStage::Compute, cs));
        if (vs.object == nullptr || fs.object == nullptr || cs.object == nullptr) return;
        constexpr std::uint32_t kFrames = 40, kCameras = 3, kRing = 8, kSide = 256;
        static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
        static const r::VertexBufferLayout layouts[] = {{12, false}};
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.object.get();
        pd.fragment = fs.object.get();
        pd.attributes = attrs;
        pd.vertex_buffers = layouts;
        pd.raster.cull = r::CullMode::None;
        pd.color_count = 1;
        pd.color_formats[0] = r::Format::RGBA8Unorm;
        pd.name = "camera-draw";
        const r::PipelineHandle draw = dev.create_graphics_pipeline(pd);
        r::ComputePipelineDesc cd;
        cd.compute = cs.object.get();
        cd.name = "camera-compute";
        const r::PipelineHandle compute = dev.create_compute_pipeline(cd);
        const float triangle[] = {-1.0f, -1.0f, 0.5f, 3.0f, -1.0f, 0.5f, -1.0f, 3.0f, 0.5f};
        r::BufferDesc vbd;
        vbd.size = sizeof triangle;
        vbd.usage = r::BufferUsage::Vertex;
        vbd.memory = r::MemoryKind::Upload;
        vbd.name = "camera-triangle";
        const r::BufferHandle vb = dev.create_buffer(vbd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(triangle), sizeof triangle));
        r::BufferDesc bd;
        bd.size = 4096;
        bd.usage = r::BufferUsage::Storage;
        bd.memory = r::MemoryKind::Device;
        bd.name = "camera-result";
        r::TextureDesc td;
        td.width = td.height = kSide;
        td.format = r::Format::RGBA8Unorm;
        td.usage = r::TextureUsage::RenderTarget;
        td.name = "camera-picture";
        std::vector<r::BufferHandle> results;  // one for every camera of every frame in flight: its writer waits for no earlier frame
        for (std::uint32_t i = 0; i < kCameras * kRing; ++i) results.push_back(dev.create_buffer(bd));
        std::vector<r::TextureHandle> pictures;
        std::vector<r::CommandList*> lists;
        for (std::uint32_t c = 0; c < kCameras; ++c) {
            pictures.push_back(dev.create_texture(td));
            lists.push_back(dev.create_command_list(r::QueueType::Graphics, "camera"));
        }
        const auto push = [](r::CommandList& l, std::uint32_t loops) {
            const float limit = 1e30f, decay = 0.9999999f;
            std::uint32_t words[8] = {loops, 1, 0, 0, 0, 0, 0, 0};
            std::memcpy(&words[3], &limit, 4);
            std::memcpy(&words[4], &decay, 4);
            l.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words), sizeof words));
        };
        const std::uint32_t loops = dev.capabilities().software ? 100u : 3000u;  // a software device runs both one after the other: short there
        for (std::uint32_t cameras = 1; cameras <= kCameras; ++cameras) {
            const r::FrameGpuSpanScope span_scope(dev);
            std::uint64_t sum = 0;
            std::uint32_t answered = 0;
            std::deque<std::uint64_t> open;
            const auto read = [&] {
                std::uint64_t ns = 0;
                if (dev.frame_gpu_span(open.front(), ns)) { sum += ns; ++answered; }
                open.pop_front();
            };
            const auto start = std::chrono::steady_clock::now();
            for (std::uint32_t f = 0; f < kFrames; ++f) {
                dev.begin_frame();
                open.push_back(dev.frame_index());
                for (std::uint32_t c = 0; c < cameras; ++c) {
                    r::CommandList& l = *lists[c];
                    l.begin();
                    r::ComputePassDesc cp;
                    cp.name = "camera-compute";
                    l.begin_compute_pass(cp);
                    l.set_pipeline(compute);
                    l.set_parameter_buffer(r::BindingKind::StorageBuffer, cs.data_slot, results[(f % kRing) * kCameras + c], 0);
                    push(l, loops / cameras);
                    l.dispatch(kSide / 8, kSide / 8, 1);
                    l.end_compute_pass();
                    const r::TextureBarrier to_draw[] = {{pictures[c], r::ResourceState::Undefined, r::ResourceState::RenderTarget}};
                    l.barrier(to_draw, {});
                    r::RenderPassDesc rp;
                    rp.name = "camera-draw";
                    rp.color_count = 1;
                    rp.colors[0].texture = pictures[c];
                    l.begin_render_pass(rp);
                    l.set_pipeline(draw);
                    l.set_viewport(r::Viewport{0, 0, static_cast<float>(kSide), static_cast<float>(kSide), 0, 1});
                    l.set_scissor(r::Rect{0, 0, kSide, kSide});
                    l.set_vertex_buffer(0, vb, 0);
                    push(l, loops / cameras);
                    l.draw(3, 1, 0, 0);
                    l.end_render_pass();
                    l.end();
                    r::CommandList* const one[] = {&l};
                    (void)dev.submit(r::QueueType::Graphics, one);
                }
                dev.end_frame();
                if (open.size() == 7) read();
            }
            dev.wait_idle();
            while (!open.empty()) read();
            const double passed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(), times = static_cast<double>(sum) / 1e6;
            std::printf("    %u camera(s): %u of %u frames read, their GPU times %.2f ms, passed %.2f ms (%.2f)\n", cameras, answered, kFrames, times, passed, times / passed);
            JAGE_CHECK(answered == kFrames && times > 0 && times <= passed);
        }
        for (r::CommandList* l : lists) dev.destroy_command_list(l);
        for (const r::TextureHandle t : pictures) dev.destroy(t);
        for (const r::BufferHandle b : results) dev.destroy(b);
        for (const r::PipelineHandle h : {draw, compute}) dev.destroy(h);
        dev.destroy(vb);
    });
}

// A bindless read in the next command buffer of a queue follows a slow producer only when it is declared by use_resources (manual 08, "Ordering of command buffers").
JAGE_TEST(lists, a_declared_bindless_read_follows_a_slow_producer_of_the_queue) {
    if (!jage::test::require_native_backend("this case's rendering", suite_desc().backend)) return;
    std::unique_ptr<r::Device> dev = r::create_device(suite_desc());
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr || dev->capabilities().backend != r::Backend::Metal) { std::printf("    not Metal: its barriers order the passes\n"); return; }
    OrderingShader vs, fs, cs;
    JAGE_CHECK(compile_ordering(*dev, "vsSlow", r::ShaderStage::Vertex, vs) && compile_ordering(*dev, "fsSlow", r::ShaderStage::Fragment, fs) && compile_ordering(*dev, "csConsume", r::ShaderStage::Compute, cs));
    if (vs.object == nullptr || fs.object == nullptr || cs.object == nullptr) return;
    static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
    static const r::VertexBufferLayout layouts[] = {{12, false}};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.fragment = fs.object.get();
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.raster.cull = r::CullMode::None;
    pd.color_count = 1;
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.name = "ordering-slow";
    const r::PipelineHandle slow_pipe = dev->create_graphics_pipeline(pd);
    r::ComputePipelineDesc cd;
    cd.compute = cs.object.get();
    cd.name = "ordering-consume";
    const r::PipelineHandle consume_pipe = dev->create_compute_pipeline(cd);
    const float triangle[] = {-1.0f, -1.0f, 0.5f, 3.0f, -1.0f, 0.5f, -1.0f, 3.0f, 0.5f};
    r::BufferDesc vbd;
    vbd.size = sizeof triangle;
    vbd.usage = r::BufferUsage::Vertex;
    vbd.memory = r::MemoryKind::Upload;
    vbd.name = "ordering-triangle";
    const r::BufferHandle vb = dev->create_buffer(vbd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(triangle), sizeof triangle));
    r::BufferDesc rd;
    rd.size = 16;
    rd.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    rd.memory = r::MemoryKind::Device;
    rd.name = "ordering-result";
    const r::BufferHandle result = dev->create_buffer(rd);
    r::BufferDesc down;
    down.size = 16;
    down.usage = r::BufferUsage::CopyDest;
    down.memory = r::MemoryKind::Readback;
    down.name = "ordering-readback";
    const r::BufferHandle readback = dev->create_buffer(down);
    const r::QueryPoolHandle producer_times = dev->create_query_pool(2);
    r::CommandList* lists[2];
    for (r::CommandList*& l : lists) l = dev->create_command_list(r::QueueType::Graphics, "ordering");
    constexpr std::uint32_t kRuns = 20;
    const std::int64_t began = p::monotonic_ns();
    std::uint32_t right = 0, timed = 0;
    double min_gpu_ms = 1e9, max_gpu_ms = 0.0;
    r::ResourceState result_state = r::ResourceState::Common;
    std::vector<r::TextureHandle> targets;
    for (std::uint32_t run = 0; run < kRuns; ++run) {
        r::TextureDesc td;
        td.width = td.height = 4;
        td.format = r::Format::RGBA8Unorm;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.name = "ordering-target";
        const r::TextureHandle target = dev->create_texture(td);
        targets.push_back(target);
        const std::uint32_t marker = run + 1;
        const float limit = 1e30f, decay = 0.9999999f;
        // 200,000 iterations beats the unordered consumer 20 of 20 while staying below the measured hang range
        std::uint32_t slow_push[8] = {200000u, marker, 0, 0, 0, 0, 0, 0}, consume_push[8] = {0, 0, dev->bindless_index(target), 0, 0, 0, 0, 0};
        std::memcpy(&slow_push[3], &limit, 4);
        std::memcpy(&slow_push[4], &decay, 4);
        lists[0]->begin();
        const r::TextureBarrier to_draw[] = {{target, r::ResourceState::Undefined, r::ResourceState::RenderTarget}};
        lists[0]->barrier(to_draw, {});
        r::RenderPassDesc rp;
        rp.name = "slow";
        rp.color_count = 1;
        rp.colors[0].texture = target;
        rp.timestamps = producer_times;
        rp.timestamp_begin = 0;
        rp.timestamp_end = 1;
        lists[0]->begin_render_pass(rp);
        lists[0]->set_pipeline(slow_pipe);
        lists[0]->set_viewport(r::Viewport{0, 0, 4, 4, 0, 1});
        lists[0]->set_scissor(r::Rect{0, 0, 4, 4});
        lists[0]->set_vertex_buffer(0, vb, 0);
        lists[0]->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(slow_push), sizeof slow_push));
        lists[0]->draw(3, 1, 0, 0);
        lists[0]->end_render_pass();
        // the transition to the read state follows the producer, so the consumer's pass has no state change of its own
        const r::TextureBarrier to_read[] = {{target, r::ResourceState::RenderTarget, r::ResourceState::ShaderRead}};
        lists[0]->barrier(to_read, {});
        lists[0]->end();
        // the consumer reads the texture through the bindless table, declared as the render graph declares every read
        lists[1]->begin();
        const r::BufferBarrier to_write[] = {{result, result_state, r::ResourceState::ShaderWrite}};
        lists[1]->barrier({}, to_write);
        const r::TextureHandle declared[] = {target};
        lists[1]->use_resources(declared, {});
        r::ComputePassDesc cp;
        cp.name = "consume";
        lists[1]->begin_compute_pass(cp);
        lists[1]->set_pipeline(consume_pipe);
        lists[1]->set_parameter_buffer(r::BindingKind::StorageBuffer, cs.data_slot, result, 0);
        lists[1]->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(consume_push), sizeof consume_push));
        lists[1]->dispatch(1, 1, 1);
        lists[1]->end_compute_pass();
        const r::BufferBarrier to_copy[] = {{result, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
        lists[1]->barrier({}, to_copy);
        lists[1]->copy_buffer(result, 0, readback, 0, 16);
        lists[1]->end();
        r::CommandList* batch[] = {lists[0], lists[1]};
        dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, batch));
        std::uint64_t ts[2] = {};
        if (dev->resolve_timestamps(producer_times, ts) && ts[1] > ts[0]) {
            const double gpu_ms = static_cast<double>(ts[1] - ts[0]) / 1e6;
            min_gpu_ms = std::min(min_gpu_ms, gpu_ms);
            max_gpu_ms = std::max(max_gpu_ms, gpu_ms);
            ++timed;
        }
        result_state = r::ResourceState::CopySource;
        const auto* word = static_cast<const std::uint32_t*>(dev->map(readback));
        float red = -1.0f;
        if (word != nullptr) std::memcpy(&red, word, 4);
        if (std::fabs(red - static_cast<float>(marker) / 255.0f) < 0.0005f) ++right;
        else std::printf("    run %u read red %g, the producer's marker is %g\n", run, static_cast<double>(red), static_cast<double>(static_cast<float>(marker) / 255.0f));
        dev->unmap(readback);
    }
    std::printf("    %u of %u consumers read the marker of the slow producer before them (%.1f ms wall; producer GPU %.2f..%.2f ms over %u runs)\n",
                right, kRuns, static_cast<double>(p::monotonic_ns() - began) / 1e6, timed > 0 ? min_gpu_ms : 0.0, max_gpu_ms, timed);
    JAGE_CHECK(right == kRuns && timed == kRuns);
    JAGE_CHECK(jage::test::timing_holds("ordering producer GPU time", "0.5 to 30 ms", [&] {
        return jage::test::TimingMeasure{min_gpu_ms >= 0.5 && max_gpu_ms <= 30.0, std::to_string(min_gpu_ms) + ".." + std::to_string(max_gpu_ms) + " ms"};
    }));
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0);
    for (r::CommandList* l : lists) dev->destroy_command_list(l);
    for (const r::TextureHandle t : targets) dev->destroy(t);
    dev->destroy(producer_times);
    dev->destroy(readback);
    dev->destroy(result);
    dev->destroy(vb);
    dev->destroy(consume_pipe);
    dev->destroy(slow_pipe);
}

// Metal ends a buffer that waits on the GPU for five seconds: a wait goes in with the buffer it waits for, not while Metal still schedules that one.
JAGE_TEST(lists, a_wait_for_a_queue_that_starts_late_does_not_run_into_metals_limit) {
#if !defined(__APPLE__)
    std::printf("    not Metal: skipped\n");
#else
    if (!jage::test::require_native_backend("late Metal queue start", suite_desc().backend)) return;
    std::unique_ptr<r::Device> dev = r::create_device(suite_desc());
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr || dev->capabilities().backend != r::Backend::Metal) { std::printf("    not Metal: skipped\n"); return; }
    struct Release { ~Release() { r::metal_faults::release_held_queue(); } } release;
    const jage::test::HangDeadline deadline(30.0);
    // two holds of 3.5 s one after the other: neither is over the limit, the wait behind both is
    r::metal_faults::hold_next_graphics_submit();
    (void)dev->submit(r::QueueType::Graphics, {});
    r::metal_faults::hold_next_graphics_submit();
    const std::uint64_t awaited = dev->submit(r::QueueType::Graphics, {});
    dev->queue_wait(r::QueueType::Copy, r::QueueType::Graphics, awaited);
    const std::uint64_t copied = dev->submit(r::QueueType::Copy, {});
    jage::platform::sleep_ns(3'500'000'000);
    r::metal_faults::release_oldest_hold();
    jage::platform::sleep_ns(3'500'000'000);
    const bool in_order = dev->completed_value(r::QueueType::Graphics) < awaited && dev->completed_value(r::QueueType::Copy) < copied;
    r::metal_faults::release_oldest_hold();
    dev->wait_idle();
    std::printf("    %s, %llu command buffers failed\n", in_order ? "both queues waited" : "a queue ran ahead", static_cast<unsigned long long>(dev->gpu_errors()));
    JAGE_CHECK(in_order && dev->completed_value(r::QueueType::Copy) >= copied);
    JAGE_CHECK(dev->gpu_errors() == 0 && dev->lost_reason().empty());
#endif
}

// A Metal wait on an unsignalled value after a prior counted failure with nothing in flight abandons, emits an rhi Error and sets lost_reason (manual 08, "Device loss").
JAGE_TEST(lists, a_wait_on_a_stopped_metal_queue_abandons_and_marks_the_device_lost) {
#if !defined(__APPLE__)
    std::printf("    not Metal: skipped\n");
#else
    if (!jage::test::require_native_backend("stopped Metal queue wait", suite_desc().backend)) return;
    std::unique_ptr<r::Device> dev = r::create_device(suite_desc());
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr || dev->capabilities().backend != r::Backend::Metal) { std::printf("    not Metal: skipped\n"); return; }
    struct Capture {
        std::mutex mutex;
        std::vector<std::string> errors;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
        Capture() {
            prev = jage::core::diagnostic_sink(&prev_user);
            jage::core::set_diagnostic_sink(&sink, this);
        }
        ~Capture() { jage::core::set_diagnostic_sink(prev, prev_user); }
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto* self = static_cast<Capture*>(user);
            if (d.severity == jage::core::Severity::Error && d.subsystem == "rhi") {
                std::lock_guard lock(self->mutex);
                self->errors.emplace_back(d.message);
            }
            if (self->prev != nullptr) self->prev(d, self->prev_user);
        }
    } capture;
    struct FaultReset {
        ~FaultReset() { r::metal_faults::drop_submits_unsignalled(0); }
    } reset_fault;
    r::metal_faults::drop_submits_unsignalled(1);
    const std::uint64_t unsignalled = dev->submit(r::QueueType::Graphics, {});
    JAGE_CHECK(dev->gpu_errors() >= 1 && dev->completed_value(r::QueueType::Graphics) < unsignalled && dev->lost_reason().empty());
    const std::int64_t began = p::monotonic_ns();
    const jage::test::HangDeadline deadline(15.0);
    dev->wait(r::QueueType::Graphics, unsignalled);
    JAGE_CHECK(deadline.open());
    dev->wait_idle();
    JAGE_CHECK(deadline.open());
    const double elapsed_ms = static_cast<double>(p::monotonic_ns() - began) / 1e6;
    bool saw_abandoned = false;
    {
        std::lock_guard lock(capture.mutex);
        for (const std::string& e : capture.errors)
            if (e.find("abandoned: the queue stopped") != std::string::npos) saw_abandoned = true;
    }
    const std::string lost = dev->lost_reason();
    std::printf("    stopped Metal queue wait abandoned in %.0f ms; lost_reason: %s\n", elapsed_ms, lost.c_str());
    JAGE_CHECK(saw_abandoned && !lost.empty());
#endif
}

// A single recovery-class list failure raises its event in the handler, keeps lost_reason empty and lets the next frame present; SubmissionsIgnored loses the device (manual 08, "Device loss").
JAGE_TEST(lists, a_recovered_metal_list_failure_keeps_the_device_alive_while_submissions_ignored_loses_it) {
#if !defined(__APPLE__)
    std::printf("    not Metal: skipped\n");
#else
    if (!jage::test::require_native_backend("recovered Metal list failure", suite_desc().backend)) return;
    std::unique_ptr<r::Device> dev = r::create_device(suite_desc());
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr || dev->capabilities().backend != r::Backend::Metal) { std::printf("    not Metal: skipped\n"); return; }
    struct Capture {
        std::mutex mutex;
        std::vector<std::string> errors;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
        Capture() {
            prev = jage::core::diagnostic_sink(&prev_user);
            jage::core::set_diagnostic_sink(&sink, this);
        }
        ~Capture() { jage::core::set_diagnostic_sink(prev, prev_user); }
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto* self = static_cast<Capture*>(user);
            if (d.severity == jage::core::Severity::Error && d.subsystem == "rhi") {
                std::lock_guard lock(self->mutex);
                self->errors.emplace_back(d.message);
            }
            if (self->prev != nullptr) self->prev(d, self->prev_user);
        }
    } capture;
    struct FaultReset {
        ~FaultReset() {
            r::metal_faults::fail_list_submits(0);
            r::metal_faults::drop_submits_unsignalled(0);
        }
    } reset_fault;
    void* layer = jage_test_metal_layer();
    struct LayerGuard {
        void* p;
        ~LayerGuard() { jage_test_release_metal_layer(p); }
    } layer_guard{layer};
    r::SwapchainDesc sd;
    sd.surface.layer_or_hwnd = layer;
    sd.width = 64;
    sd.height = 64;
    sd.vsync_count = 0;
    const r::SwapchainHandle sc = dev->create_swapchain(sd);
    JAGE_CHECK(sc.valid());
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "recovery-frame");
    JAGE_CHECK(cl != nullptr);
    if (!sc.valid() || cl == nullptr) return;
    const jage::test::HangDeadline deadline(15.0);

    // 1. A single failed list buffer of the recovery class signals its event from its completion handler and leaves the device alive.
    dev->begin_frame();
    const r::TextureHandle first_img = dev->acquire_image(sc);
    JAGE_CHECK(first_img.valid());
    cl->begin();
    if (first_img.valid()) {
        r::RenderPassDesc pass;
        pass.name = "failed-recovery-pass";
        pass.color_count = 1;
        pass.colors[0].texture = first_img;
        cl->begin_render_pass(pass);
        cl->end_render_pass();
    }
    cl->end();
    r::CommandList* const one[] = {cl};
    const std::int64_t t0 = p::monotonic_ns();
    r::metal_faults::fail_list_submits(1, r::metal_faults::ListFailure::Recovery);
    const std::uint64_t v_rec = dev->submit(r::QueueType::Graphics, one);
    dev->wait(r::QueueType::Graphics, v_rec);
    const double rec_wait_ms = static_cast<double>(p::monotonic_ns() - t0) / 1e6;
    dev->end_frame();
    dev->wait_idle();
    bool saw_abandoned_on_recovery = false;
    {
        std::lock_guard lock(capture.mutex);
        for (const std::string& e : capture.errors)
            if (e.find("abandoned: the queue stopped") != std::string::npos) saw_abandoned_on_recovery = true;
    }
    JAGE_CHECK(deadline.open() && !saw_abandoned_on_recovery);
    JAGE_CHECK(dev->completed_value(r::QueueType::Graphics) >= v_rec && dev->gpu_errors() == 1 && dev->gpu_recovery_errors() == 1 && dev->lost_reason().empty());

    // the hang paused the device, and wait_idle returned once an empty buffer had come back
    JAGE_CHECK(dev->gpu_pauses().count == 1 && dev->gpu_pauses().ns >= 250'000'000 && dev->refused_submits() == 0);

    // 2. The next frame acquires, submits and presents cleanly.
    dev->begin_frame();
    const r::TextureHandle next_img = dev->acquire_image(sc);
    JAGE_CHECK(next_img.valid());
    if (next_img.valid()) {
        cl->begin();
        r::RenderPassDesc pass;
        pass.name = "next-frame-pass";
        pass.color_count = 1;
        pass.colors[0].texture = next_img;
        cl->begin_render_pass(pass);
        cl->end_render_pass();
        cl->end();
        const std::uint64_t v_next = dev->submit(r::QueueType::Graphics, one);
        dev->present(sc);
        dev->wait(r::QueueType::Graphics, v_next);
        JAGE_CHECK(dev->completed_value(r::QueueType::Graphics) >= v_next);
    }
    dev->end_frame();
    dev->wait_idle();
    JAGE_CHECK(deadline.open() && dev->gpu_errors() == 1 && dev->gpu_recovery_errors() == 1 && dev->lost_reason().empty());

    // 3. Even an abandoned wait whose failures are all recovery failures does not lose the device.
    r::metal_faults::drop_submits_unsignalled(1, true);
    const std::uint64_t v_unsig = dev->submit(r::QueueType::Graphics, {});
    dev->wait(r::QueueType::Graphics, v_unsig);
    dev->wait_idle();
    JAGE_CHECK(deadline.open() && dev->gpu_errors() == 2 && dev->gpu_recovery_errors() == 2 && dev->lost_reason().empty());

    // a submit while the card stands is refused, its wait returns, and a texture made then has its contents once the card answers
    r::metal_faults::fail_list_submits(1, r::metal_faults::ListFailure::Recovery);
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, {}));
    while (dev->gpu_pauses().count == 1 && deadline.open()) std::this_thread::yield();
    const std::vector<std::uint8_t> texels(std::size_t{4} * 16 * 16, 0x5a);
    r::TextureDesc made;
    made.width = made.height = 16;
    made.format = r::Format::RGBA8Unorm;
    made.usage = r::TextureUsage::Sampled;
    const std::uint64_t dropped = dev->upload_stats().dropped_bytes, batches = dev->upload_stats().batches;
    const r::TextureHandle paused = dev->create_texture(made, texels);
    const std::uint64_t v_refused = dev->submit(r::QueueType::Graphics, {});
    dev->wait(r::QueueType::Graphics, v_refused);
    JAGE_CHECK(paused.valid() && dev->refused_submits() == 1 && dev->completed_value(r::QueueType::Graphics) >= v_refused && dev->upload_stats().batches == batches);
    dev->wait_idle();
    (void)dev->submit(r::QueueType::Graphics, {});
    dev->wait_idle();
    JAGE_CHECK(dev->refused_submits() == 1 && dev->upload_stats().batches == batches + 1 && dev->upload_stats().dropped_bytes == dropped && dev->lost_reason().empty());
    dev->destroy(paused);

    // 4. SubmissionsIgnored marks the device lost and still completes the wait.
    r::metal_faults::fail_list_submits(1, r::metal_faults::ListFailure::SubmissionsIgnored);
    const std::uint64_t v_lost = dev->submit(r::QueueType::Graphics, {});
    dev->wait(r::QueueType::Graphics, v_lost);
    dev->wait_idle();
    const std::string lost = dev->lost_reason();
    std::printf("    recovery list failure wait %.1f ms (lost_reason empty, next frame presented); SubmissionsIgnored lost_reason: %s\n", rec_wait_ms, lost.c_str());
    JAGE_CHECK(deadline.open() && dev->gpu_errors() == 4 && dev->gpu_recovery_errors() == 3);
    JAGE_CHECK(!lost.empty() && lost.find("kIOGPUCommandBufferCallbackErrorSubmissionsIgnored") != std::string::npos);

    dev->destroy_command_list(cl);
    dev->destroy_swapchain(sc);
    dev.reset();
#endif
}

// Provokes a Metal GPU hang on an over-long encoder and checks own-encoder vs innocent-victim reporting (manual 08).
// The queue is held until both buffers are committed: Metal names no victim that it received after the recovery began.
JAGE_TEST(hang, an_overlong_encoder_hang_is_reported_as_the_works_failure_while_a_victim_stays_innocent) {
#if !defined(__APPLE__)
    std::printf("    not Metal: skipped\n");
#else
    if (!jage::test::require_native_backend("overlong encoder hang", suite_desc().backend)) return;
    struct Capture {
        std::mutex mutex;
        std::vector<std::string> errors;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
        Capture() {
            prev = jage::core::diagnostic_sink(&prev_user);
            jage::core::set_diagnostic_sink(&sink, this);
        }
        ~Capture() { jage::core::set_diagnostic_sink(prev, prev_user); }
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto* self = static_cast<Capture*>(user);
            if (d.severity == jage::core::Severity::Error && d.subsystem == "rhi") {
                std::lock_guard lock(self->mutex);
                self->errors.emplace_back(d.message);
            }
            if (self->prev != nullptr) self->prev(d, self->prev_user);
        }
    } capture;
    std::string own_error, victim_error, lost_after_hang, lost_after_clean, lost_after_recovery_stall;
    std::uint64_t total_errors = 0, recovery_errors = 0, errors_after_clean = 0, recovery_after_clean = 0;
    double wall_ms = 0.0;
    struct FaultReset {
        ~FaultReset() {
            r::metal_faults::drop_submits_unsignalled(0);
            r::metal_faults::release_held_queue();
        }
    } reset_fault;
    const jage::test::HangDeadline deadline(15.0);
    bool succeeded = false;
    constexpr std::uint32_t kVictimTries = 4;
    std::uint32_t victimless = 0;
    // A pass that ends before Metal's watchdog acts is no hang: such a try runs again with four times the loops.
    constexpr std::uint32_t kMostLoops = 192000000u;
    std::uint32_t loops = 12000000u;
    // Retry if a foreign GPU recovery discarded overlong-list before it could hang, if it ended unhung, or if Metal failed it alone.
    while (deadline.open()) {
        std::unique_ptr<r::Device> dev = r::create_device(suite_desc());
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr || dev->capabilities().backend != r::Backend::Metal) { std::printf("    not Metal: skipped\n"); return; }
        {
            std::lock_guard lock(capture.mutex);
            capture.errors.clear();
        }
        OrderingShader vs, fs;
        JAGE_CHECK(compile_ordering(*dev, "vsSlow", r::ShaderStage::Vertex, vs) && compile_ordering(*dev, "fsSlow", r::ShaderStage::Fragment, fs));
        if (vs.object == nullptr || fs.object == nullptr) return;
        static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
        static const r::VertexBufferLayout layouts[] = {{12, false}};
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.object.get();
        pd.fragment = fs.object.get();
        pd.attributes = attrs;
        pd.vertex_buffers = layouts;
        pd.raster.cull = r::CullMode::None;
        pd.color_count = 1;
        pd.color_formats[0] = r::Format::RGBA8Unorm;
        pd.name = "overlong-slow";
        const r::PipelineHandle pipe = dev->create_graphics_pipeline(pd);
        const float tri[] = {-1.0f, -1.0f, 0.5f, 3.0f, -1.0f, 0.5f, -1.0f, 3.0f, 0.5f};
        r::BufferDesc vbd;
        vbd.size = sizeof tri;
        vbd.usage = r::BufferUsage::Vertex;
        vbd.memory = r::MemoryKind::Upload;
        vbd.name = "overlong-tri";
        const r::BufferHandle vb = dev->create_buffer(vbd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(tri), sizeof tri));
        r::TextureDesc td;
        td.width = td.height = 4;
        td.format = r::Format::RGBA8Unorm;
        td.usage = r::TextureUsage::RenderTarget;
        td.name = "overlong-target";
        const r::TextureHandle tex = dev->create_texture(td);
        td.name = "victim-target";
        const r::TextureHandle tex2 = dev->create_texture(td);
        r::CommandList* l0 = dev->create_command_list(r::QueueType::Graphics, "overlong-list");
        r::CommandList* l1 = dev->create_command_list(r::QueueType::Graphics, "victim-list");
        const float limit = 1e30f, decay = 0.9999999f;
        std::uint32_t overlong_push[8] = {loops, 1, 0, 0, 0, 0, 0, 0};
        std::memcpy(&overlong_push[3], &limit, 4);
        std::memcpy(&overlong_push[4], &decay, 4);
        std::uint32_t victim_push[8] = {100u, 2, 0, 0, 0, 0, 0, 0};
        std::memcpy(&victim_push[3], &limit, 4);
        std::memcpy(&victim_push[4], &decay, 4);

        l0->begin();
        r::RenderPassDesc rp;
        rp.name = "overlong-pass";
        rp.color_count = 1;
        rp.colors[0].texture = tex;
        l0->begin_render_pass(rp);
        l0->set_pipeline(pipe);
        l0->set_viewport(r::Viewport{0, 0, 4, 4, 0, 1});
        l0->set_scissor(r::Rect{0, 0, 4, 4});
        l0->set_vertex_buffer(0, vb, 0);
        l0->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(overlong_push), sizeof overlong_push));
        l0->draw(3, 1, 0, 0);
        l0->end_render_pass();
        l0->end();

        l1->begin();
        r::RenderPassDesc rp2;
        rp2.name = "victim-pass";
        rp2.color_count = 1;
        rp2.colors[0].texture = tex2;
        l1->begin_render_pass(rp2);
        l1->set_pipeline(pipe);
        l1->set_viewport(r::Viewport{0, 0, 4, 4, 0, 1});
        l1->set_scissor(r::Rect{0, 0, 4, 4});
        l1->set_vertex_buffer(0, vb, 0);
        l1->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(victim_push), sizeof victim_push));
        l1->draw(3, 1, 0, 0);
        l1->end_render_pass();
        l1->end();

        r::CommandList* batch[] = {l0, l1};
        r::metal_faults::hold_next_graphics_submit();
        const std::uint64_t both = dev->submit(r::QueueType::Graphics, batch);
        const std::int64_t t0 = p::monotonic_ns();
        r::metal_faults::release_held_queue();
        dev->wait(r::QueueType::Graphics, both);
        dev->wait_idle();
        wall_ms = static_cast<double>(p::monotonic_ns() - t0) / 1e6;
        total_errors = dev->gpu_errors();
        recovery_errors = dev->gpu_recovery_errors();
        lost_after_hang = dev->lost_reason();
        own_error.clear();
        victim_error.clear();
        {
            std::lock_guard lock(capture.mutex);
            for (const std::string& e : capture.errors) {
                if (e.find("command buffer overlong-list failed:") != std::string::npos) own_error = e;
                if (e.find("command buffer victim-list failed:") != std::string::npos) victim_error = e;
            }
        }
        const bool own_was_victim = own_error.find("kIOGPUCommandBufferCallbackErrorInnocentVictim") != std::string::npos;
        const bool ran_through = total_errors == 0;
        if (!own_was_victim && !ran_through) {
            // The device stays alive after its own hang: one clean submit completes without new errors and resets the clean point.
            r::CommandList* l2 = dev->create_command_list(r::QueueType::Graphics, "clean-after-hang");
            l2->begin();
            r::RenderPassDesc rp3;
            rp3.name = "clean-after-hang-pass";
            rp3.color_count = 1;
            rp3.colors[0].texture = tex2;
            l2->begin_render_pass(rp3);
            l2->set_pipeline(pipe);
            l2->set_viewport(r::Viewport{0, 0, 4, 4, 0, 1});
            l2->set_scissor(r::Rect{0, 0, 4, 4});
            l2->set_vertex_buffer(0, vb, 0);
            l2->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(victim_push), sizeof victim_push));
            l2->draw(3, 1, 0, 0);
            l2->end_render_pass();
            l2->end();
            r::CommandList* clean_batch[] = {l2};
            dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, clean_batch));
            dev->wait_idle();
            errors_after_clean = dev->gpu_errors();
            recovery_after_clean = dev->gpu_recovery_errors();
            lost_after_clean = dev->lost_reason();
            dev->destroy_command_list(l2);
            // After that clean completion, a later recovery-class stall with nothing in flight must not mark the device lost.
            r::metal_faults::drop_submits_unsignalled(1, true);
            const std::uint64_t unsig = dev->submit(r::QueueType::Graphics, {});
            dev->wait(r::QueueType::Graphics, unsig);
            dev->wait_idle();
            lost_after_recovery_stall = dev->lost_reason();
        }
        dev->destroy_command_list(l0);
        dev->destroy_command_list(l1);
        dev->destroy(tex);
        dev->destroy(tex2);
        dev->destroy(vb);
        dev->destroy(pipe);
        dev.reset();
        // No victim named is Metal's answer only with one failure counted, the hang itself; any other count is judged below.
        const bool no_victim = !own_was_victim && victim_error.empty() && total_errors == 1 && recovery_errors == 0;
        if (ran_through) {
            const std::uint32_t longer = std::min(loops * 4u, kMostLoops);
            std::printf("    overlong-list ran its %u loops in %.1f ms and Metal reported no hang: once more with %u\n", loops, wall_ms, longer);
            loops = longer;
        } else if (no_victim && ++victimless < kVictimTries) {
            std::printf("    try %u: Metal failed overlong-list alone and ran victim-list (gpu_errors=1 recovery=0): once more\n", victimless);
            JAGE_CHECK(lost_after_hang.empty() && errors_after_clean == 1 && recovery_after_clean == 0 && lost_after_clean.empty() && lost_after_recovery_stall.empty());
        } else if (!own_was_victim) {
            succeeded = true;
            break;
        }
        p::sleep_ns(100'000'000);
    }
    JAGE_CHECK(succeeded);
    std::printf("    overlong hang in %.1f ms: gpu_errors=%llu recovery=%llu; after clean submit: gpu_errors=%llu recovery=%llu\n",
                wall_ms, static_cast<unsigned long long>(total_errors), static_cast<unsigned long long>(recovery_errors),
                static_cast<unsigned long long>(errors_after_clean), static_cast<unsigned long long>(recovery_after_clean));
    std::printf("    own: %s\n", own_error.c_str());
    std::printf("    victim: %s\n", victim_error.c_str());

    JAGE_CHECK(!own_error.empty());
    JAGE_CHECK(own_error.find("encoder overlong-pass") != std::string::npos);
    JAGE_CHECK(own_error.find("ran too long without a point to switch away") != std::string::npos);
    // on a busy GPU Metal leaves the hung encoder affected, not faulted, and the text names both causes
    JAGE_CHECK(own_error.find(own_error.find("overlong-pass faulted") != std::string::npos ? "split its work across passes or thread groups" : "or another process hung the GPU") != std::string::npos);
    JAGE_CHECK(!r::names_gpu_recovery(own_error));

    JAGE_CHECK(!victim_error.empty());
    JAGE_CHECK(victim_error.find("kIOGPUCommandBufferCallbackErrorInnocentVictim") != std::string::npos);
    JAGE_CHECK(victim_error.find("ran too long") == std::string::npos);
    JAGE_CHECK(r::names_gpu_recovery(victim_error));

    JAGE_CHECK(total_errors == 2 && recovery_errors == 1);
    JAGE_CHECK(lost_after_hang.empty());
    JAGE_CHECK(errors_after_clean == total_errors && recovery_after_clean == recovery_errors && lost_after_clean.empty());
    JAGE_CHECK(lost_after_recovery_stall.empty());
#endif
}

// One encoder may run far past the time at which Metal's watchdog ends a single tile or thread group (manual 08, "Failed command buffers").
JAGE_TEST(hang, an_encoder_of_short_tiles_and_a_dispatch_of_short_groups_run_long_and_clean) {
#if !defined(__APPLE__)
    std::printf("    not Metal: skipped\n");
#else
    if (!jage::test::require_native_backend("long encoders of short units", suite_desc().backend)) return;
    // the time a 32 x 32 target hangs at on the M5 Pro (manual 08); an encoder here is long once it is 1.2 times that
    constexpr double kUnitLimitMs = 50.0;
    constexpr std::uint32_t kSide = 2048, kGroups = 256, kMostLoops = 64000u, kErrorTries = 3;
    struct Capture {
        std::mutex mutex;
        std::vector<std::string> errors;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
        Capture() {
            prev = jage::core::diagnostic_sink(&prev_user);
            jage::core::set_diagnostic_sink(&sink, this);
        }
        ~Capture() { jage::core::set_diagnostic_sink(prev, prev_user); }
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto* self = static_cast<Capture*>(user);
            if (d.severity == jage::core::Severity::Error && d.subsystem == "rhi") {
                std::lock_guard lock(self->mutex);
                self->errors.emplace_back(d.message);
            }
            if (self->prev != nullptr) self->prev(d, self->prev_user);
        }
    } capture;
    // each encoder starts short and doubles its own loops until it is long, so every GPU runs the least work that shows it
    std::uint32_t render_loops = 2000u, compute_loops = 2000u, error_tries = 0;
    double render_ms = 0.0, compute_ms = 0.0;
    std::uint64_t errors = 0;
    bool done = false, timed = false;
    const jage::test::HangDeadline deadline(60.0);
    // A try with failed buffers runs again kErrorTries times at most: every hang of this test's own would name bystanders' buffers too.
    while (deadline.open() && !done) {
        {
            std::lock_guard lock(capture.mutex);
            capture.errors.clear();
        }
        std::unique_ptr<r::Device> dev = r::create_device(suite_desc());
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr || dev->capabilities().backend != r::Backend::Metal) { std::printf("    not Metal: skipped\n"); return; }
        if (!dev->capabilities().timestamps) { std::printf("    no timestamps: skipped\n"); return; }
        OrderingShader vs, fs, cs;
        JAGE_CHECK(compile_ordering(*dev, "vsSlow", r::ShaderStage::Vertex, vs) && compile_ordering(*dev, "fsSlowPixel", r::ShaderStage::Fragment, fs) && compile_ordering(*dev, "csSlow", r::ShaderStage::Compute, cs));
        if (vs.object == nullptr || fs.object == nullptr || cs.object == nullptr) return;
        static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
        static const r::VertexBufferLayout layouts[] = {{12, false}};
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.object.get();
        pd.fragment = fs.object.get();
        pd.attributes = attrs;
        pd.vertex_buffers = layouts;
        pd.raster.cull = r::CullMode::None;
        pd.color_count = 1;
        pd.color_formats[0] = r::Format::RGBA8Unorm;
        pd.name = "short-tiles";
        const r::PipelineHandle pipe = dev->create_graphics_pipeline(pd);
        r::ComputePipelineDesc cd;
        cd.compute = cs.object.get();
        cd.name = "short-groups";
        const r::PipelineHandle compute_pipe = dev->create_compute_pipeline(cd);
        const float tri[] = {-1.0f, -1.0f, 0.5f, 3.0f, -1.0f, 0.5f, -1.0f, 3.0f, 0.5f};
        r::BufferDesc vbd;
        vbd.size = sizeof tri;
        vbd.usage = r::BufferUsage::Vertex;
        vbd.memory = r::MemoryKind::Upload;
        vbd.name = "short-tiles-tri";
        const r::BufferHandle vb = dev->create_buffer(vbd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(tri), sizeof tri));
        r::BufferDesc rd;
        rd.size = 4096;
        rd.usage = r::BufferUsage::Storage;
        rd.memory = r::MemoryKind::Device;
        rd.name = "short-groups-result";
        const r::BufferHandle result = dev->create_buffer(rd);
        r::TextureDesc td;
        td.width = td.height = kSide;
        td.format = r::Format::RGBA8Unorm;
        td.usage = r::TextureUsage::RenderTarget;
        td.name = "short-tiles-target";
        const r::TextureHandle tex = dev->create_texture(td);
        const r::QueryPoolHandle times = dev->create_query_pool(4);
        const float limit = 1e30f, decay = 0.9999999f;
        std::uint32_t push[8] = {render_loops, 1, 0, 0, 0, 0, 0, 0};
        std::memcpy(&push[3], &limit, 4);
        std::memcpy(&push[4], &decay, 4);
        std::uint32_t compute_push[8] = {compute_loops, 1, 0, 0, 0, 0, 0, 0};
        std::memcpy(&compute_push[3], &limit, 4);
        std::memcpy(&compute_push[4], &decay, 4);
        r::CommandList* l0 = dev->create_command_list(r::QueueType::Graphics, "short-tiles-list");
        r::CommandList* l1 = dev->create_command_list(r::QueueType::Graphics, "short-groups-list");
        l0->begin();
        r::RenderPassDesc rp;
        rp.name = "short-tiles-pass";
        rp.color_count = 1;
        rp.colors[0].texture = tex;
        rp.timestamps = times;
        rp.timestamp_begin = 0;
        rp.timestamp_end = 1;
        l0->begin_render_pass(rp);
        l0->set_pipeline(pipe);
        l0->set_viewport(r::Viewport{0, 0, static_cast<float>(kSide), static_cast<float>(kSide), 0, 1});
        l0->set_scissor(r::Rect{0, 0, kSide, kSide});
        l0->set_vertex_buffer(0, vb, 0);
        l0->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
        l0->draw(3, 1, 0, 0);
        l0->end_render_pass();
        l0->end();
        l1->begin();
        r::ComputePassDesc cp;
        cp.name = "short-groups-pass";
        cp.timestamps = times;
        cp.timestamp_begin = 2;
        cp.timestamp_end = 3;
        l1->begin_compute_pass(cp);
        l1->set_pipeline(compute_pipe);
        l1->set_parameter_buffer(r::BindingKind::StorageBuffer, cs.data_slot, result, 0);
        l1->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(compute_push), sizeof compute_push));
        l1->dispatch(kGroups, kGroups, 1);
        l1->end_compute_pass();
        l1->end();
        r::CommandList* batch[] = {l0, l1};
        dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, batch));
        dev->wait_idle();
        errors = dev->gpu_errors();
        std::uint64_t ts[4] = {};
        timed = errors == 0 && dev->resolve_timestamps(times, ts) && ts[1] > ts[0] && ts[3] > ts[2];
        render_ms = timed ? static_cast<double>(ts[1] - ts[0]) / 1e6 : 0.0;
        compute_ms = timed ? static_cast<double>(ts[3] - ts[2]) / 1e6 : 0.0;
        dev->destroy_command_list(l0);
        dev->destroy_command_list(l1);
        dev->destroy(times);
        dev->destroy(tex);
        dev->destroy(result);
        dev->destroy(vb);
        dev->destroy(compute_pipe);
        dev->destroy(pipe);
        dev.reset();
        const bool render_short = render_ms < kUnitLimitMs * 1.2, compute_short = compute_ms < kUnitLimitMs * 1.2;
        if (errors != 0) {
            ++error_tries;
            std::printf("    try %u of %u with failed command buffers: %llu failed at %u loops a pixel and %u a thread\n", error_tries, kErrorTries, static_cast<unsigned long long>(errors), render_loops, compute_loops);
            {
                std::lock_guard lock(capture.mutex);
                for (const std::string& e : capture.errors) std::printf("      %s\n", e.c_str());
            }
            if (error_tries >= kErrorTries) break;
            p::sleep_ns(500'000'000);
        } else if (!timed) {
            std::printf("    the timestamps of the two passes did not resolve: no time to judge\n");
            break;
        } else if ((render_short && render_loops < kMostLoops) || (compute_short && compute_loops < kMostLoops)) {
            std::printf("    %u loops a pixel: %.1f ms, %u a thread: %.1f ms; an encoder under %.0f ms doubles its loops\n", render_loops, render_ms, compute_loops, compute_ms, kUnitLimitMs * 1.2);
            if (render_short && render_loops < kMostLoops) render_loops *= 2u;
            if (compute_short && compute_loops < kMostLoops) compute_loops *= 2u;
        } else {
            done = true;
        }
    }
    std::printf("    the encoder of %u x %u pixels ran %.1f ms at %u loops a pixel, the dispatch of %u x %u groups %.1f ms at %u loops a thread, %llu failed command buffers\n", kSide, kSide, render_ms, render_loops,
                kGroups, kGroups, compute_ms, compute_loops, static_cast<unsigned long long>(errors));
    JAGE_CHECK(errors == 0);
    JAGE_CHECK(timed);
    JAGE_CHECK(done && render_ms >= kUnitLimitMs * 1.2 && compute_ms >= kUnitLimitMs * 1.2);
#endif
}

namespace {
#if defined(JAGE_RHI_VULKAN)
using jage::test::vulkan_required;
#endif

// The Vulkan device under its validation layer, or null with the reason printed; JAGE_REQUIRE_VULKAN=1 (the nightly's lavapipe run) fails without one.
std::unique_ptr<r::Device> vulkan_device(bool fixed_tables = false) {
#if defined(JAGE_RHI_VULKAN)
    if (jage::test::not_under_forced_gles("the Vulkan round", "the class refuses a Vulkan device (the run without a forced class checks it)")) return nullptr;
    r::DeviceDesc dd;
    dd.backend = r::Backend::Vulkan;
    dd.prefer_native = false;
    dd.validation = true;
    if (fixed_tables) dd.device_class = r::DeviceClass::Vk13Bounded;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr) {
        std::printf("    no graphics device: no Vulkan 1.3 device was made, the Vulkan round is not checked\n");
        JAGE_CHECK(!vulkan_required());
        return nullptr;
    }
    r::VulkanDeviceReport report;
    JAGE_CHECK(r::vulkan_device_report(*dev, report));
    std::printf("    %s%s, Vulkan %u.%u.%u, %u queues, validation layer %s\n", dev->capabilities().device_name.c_str(), dev->capabilities().software ? " (software)" : "",
                report.api_version >> 22, (report.api_version >> 12) & 0x3FFu, report.api_version & 0xFFFu, report.queues, report.validation_layer ? "on" : "off");
    if (vulkan_required()) JAGE_CHECK(report.validation_layer);
    return dev;
#else
    (void)fixed_tables;
    std::printf("    no Vulkan backend in this build: skipped\n");
    return nullptr;
#endif
}

// The validation layer's warnings and errors on the device so far, printed.
std::uint64_t vulkan_validation_messages(const r::Device& dev) {
#if defined(JAGE_RHI_VULKAN)
    r::VulkanDeviceReport report;
    if (!r::vulkan_device_report(dev, report)) return 0;
    std::printf("    vulkan validation messages: %llu\n", static_cast<unsigned long long>(report.validation_messages));
    return report.validation_messages;
#else
    (void)dev;
    return 0;
#endif
}

#if defined(JAGE_RHI_VULKAN)
r::VulkanMemoryStats vulkan_memory(const r::Device& dev) {
    r::VulkanDeviceReport report;
    (void)r::vulkan_device_report(dev, report);
    return report.memory;
}

std::vector<std::uint8_t> byte_pattern(std::size_t n, std::uint32_t seed) {
    std::vector<std::uint8_t> v(n);
    for (std::size_t i = 0; i < n; ++i) v[i] = static_cast<std::uint8_t>((i * 131u + seed * 71u + (i >> 8)) & 0xFFu);
    return v;
}
// `rows` rows of `row_bytes` at `pitch` in `got` equal the tight rows of `want`.
bool rows_equal(const std::uint8_t* got, std::span<const std::uint8_t> want, std::uint32_t row_bytes, std::uint32_t pitch, std::uint32_t rows) {
    for (std::uint32_t y = 0; y < rows; ++y)
        if (std::memcmp(got + static_cast<std::size_t>(y) * pitch, want.data() + static_cast<std::size_t>(y) * row_bytes, row_bytes) != 0) return false;
    return true;
}
#endif
}  // namespace

// Every reference case matches the shared file (Metal's) on the Vulkan device inside one level, the textured case also with its texture's
// handle in window 1, and half-float clears store the nearest half.
void vulkan_reference_round(bool fixed_tables) {
    jage::core::ThreadErrorScope errors;
    {
        std::unique_ptr<r::Device> dev = vulkan_device(fixed_tables);
        if (dev == nullptr) return;
        JAGE_CHECK(dev->capabilities().binding == r::BindingModel::BoundedTables || !fixed_tables);
        std::string dir;
        JAGE_CHECK(p::get_env("JAGE_RHI_REFERENCE_DIR", dir));
        int compared = 0;
        struct Run { const char* label; r::ReferenceOptions options; const char* only; };
        const Run runs[] = {{"", {}, nullptr}, {"storage window 1 ", {"", 1}, "textured"}};
        for (const Run& run : runs) {
            for (const r::ReferenceCase& c : r::reference_cases()) {
                if (fixed_tables && run.only != nullptr) continue;  // fixed tables are one window
                if (run.only != nullptr && c.name != run.only) continue;
                std::vector<std::uint8_t> out, ref;
                std::string error;
                const bool rendered = r::render_reference(*dev, c, out, error, run.options);
                if (!rendered) std::printf("    %s%s: %s\n", run.label, std::string(c.name).c_str(), error.c_str());
                JAGE_CHECK(rendered);
                const std::string file = p::join(dir, std::string(c.name) + (c.compute ? ".bin" : ".rgba"));
                if (!jage::test::load_reference(file, out, ref, false)) continue;
                const std::size_t diff = r::compare_reference(out, ref, 1);
                if (diff != 0) { std::printf("    %s%s: %zu bytes differ, %s\n", run.label, std::string(c.name).c_str(), diff, c.compute ? "" : r::describe_difference(out, ref, c.width).c_str()); jage::test::keep_actual(file, out); }
                JAGE_CHECK(diff == 0);
                ++compared;
            }
        }
        std::printf("    %d images compared\n", compared);
        JAGE_CHECK(compared > 0);
        std::uint16_t texel[4] = {};
        JAGE_CHECK(half_clear(*dev, texel) && nearest_halves(texel));
        JAGE_CHECK(vulkan_validation_messages(*dev) == 0);
    }
    if (errors.errors() != 0) std::printf("    %llu rhi errors, the first: %.*s\n", static_cast<unsigned long long>(errors.errors()), static_cast<int>(errors.first_error().size()), errors.first_error().data());
    JAGE_CHECK(errors.errors() == 0);  // the device's teardown included: the layer reports objects left alive there
}
JAGE_TEST(reference, vulkan_matches_the_stored_images_of_every_case) { vulkan_reference_round(false); }
// The same images through the tables of a device without descriptor indexing, which the test forces.
JAGE_TEST(reference, vulkan_with_fixed_tables_matches_the_stored_images_of_every_case) { vulkan_reference_round(true); }

// The minimal Vulkan facts: the device's name, vendor, driver and limits as the full facts, every 1.2 and 1.3 feature false; None asks nothing.
JAGE_TEST(reference, vulkan_minimal_facts_name_the_device_without_the_newer_features) {
#if defined(JAGE_RHI_VULKAN)
    r::DeviceFacts full, minimal, none;
    if (!r::vulkan_device_facts(full, true)) {
        std::printf("    no Vulkan 1.1 device: skipped\n");
        JAGE_CHECK(!vulkan_required());
        return;
    }
    JAGE_CHECK(r::vulkan_device_facts(minimal, true, r::FactsProbe::Minimal));
    std::printf("    %s: full %s, minimal %s\n", full.device_name.c_str(), r::meets_class(r::DeviceClass::Heap, full) ? "meets vk13-heap" : "below vk13-heap", r::meets_class(r::DeviceClass::Vk13Bounded, minimal) ? "meets vk13-bounded" : "meets no Vulkan class");
    JAGE_CHECK(minimal.device_name == full.device_name && minimal.vendor_id == full.vendor_id && minimal.driver_version == full.driver_version && minimal.vulkan_api == full.vulkan_api);
    JAGE_CHECK(minimal.sampled_images == full.sampled_images && minimal.samplers == full.samplers && minimal.storage_buffers == full.storage_buffers &&
               minimal.storage_images == full.storage_images && minimal.bound_sets == full.bound_sets && minimal.stage_resources == full.stage_resources);
    JAGE_CHECK(minimal.probes_skipped && !full.probes_skipped);
    JAGE_CHECK(!minimal.dynamic_rendering && !minimal.synchronization2 && !minimal.maintenance4 && !minimal.timeline_semaphore && !minimal.host_query_reset);
    JAGE_CHECK(!minimal.runtime_descriptor_array && !minimal.partially_bound && !minimal.sampled_image_update_after_bind && !minimal.storage_buffer_update_after_bind && !minimal.update_unused_while_pending);
    JAGE_CHECK(!r::meets_class(r::DeviceClass::Heap, minimal) && !r::meets_class(r::DeviceClass::Vk13Bounded, minimal));
    JAGE_CHECK(!r::vulkan_device_facts(none, true, r::FactsProbe::None) && !none.vulkan);
#else
    std::printf("    no Vulkan backend in this build: skipped\n");
#endif
}

#if defined(JAGE_RHI_VULKAN)
namespace {
// A swapchain on a surface without a window, or invalid with the reason printed; JAGE_REQUIRE_VULKAN=1 fails without one.
r::SwapchainHandle headless_swapchain(r::Device& dev, std::uint32_t width, std::uint32_t height) {
    r::SwapchainDesc sd;
    sd.headless = true;
    sd.width = width;
    sd.height = height;
    sd.format = r::Format::BGRA8Unorm;
    const r::SwapchainHandle sc = dev.create_swapchain(sd);
    if (!sc.valid()) {
        std::printf("    no VK_EXT_headless_surface swapchain: skipped\n");
        JAGE_CHECK(!vulkan_required());
    }
    return sc;
}
// One frame into an acquired image: cleared to `rgba`, back in the present layout, submitted.
void clear_image(r::Device& dev, r::TextureHandle image, const float rgba[4]) {
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "swapchain-frame");
    cl->begin();
    const r::TextureBarrier to_rt[] = {{image, r::ResourceState::Present, r::ResourceState::RenderTarget}};
    cl->barrier(to_rt, {});
    r::RenderPassDesc rp;
    rp.name = "swapchain-clear";
    rp.color_count = 1;
    rp.colors[0].texture = image;
    rp.colors[0].load = r::LoadOp::Clear;
    for (int i = 0; i < 4; ++i) rp.colors[0].clear[i] = rgba[i];
    cl->begin_render_pass(rp);
    cl->end_render_pass();
    const r::TextureBarrier to_present[] = {{image, r::ResourceState::RenderTarget, r::ResourceState::Present}};
    cl->barrier(to_present, {});
    cl->end();
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    dev.destroy_command_list(cl);
}
}  // namespace
#endif

#if defined(JAGE_RHI_VULKAN) && defined(__linux__) && !defined(__ANDROID__)
// An X11 window's swapchain: its images are the window's size whether the host hears of a resize or the driver, the present modes follow
// vsync, and a window that is hidden presents without an error.
JAGE_TEST(window, a_swapchain_follows_its_x11_window) {
    if (!jage::test::windows_allowed()) return;
    namespace p = jage::platform;
    jage::core::ThreadErrorScope errors;
    JAGE_CHECK(p::init());
    {
        std::unique_ptr<r::Device> dev = vulkan_device();
        if (dev == nullptr) return;
        r::Device& d = *dev;
        p::WindowDesc wd;
        wd.title = "jage swapchain test";
        wd.width = 200;
        wd.height = 120;
        const p::WindowId w = p::create_window(wd);
        r::SwapchainDesc sd;
        sd.surface = p::native_surface(w);
        sd.width = 200;
        sd.height = 120;
        sd.format = r::Format::BGRA8Unorm;
        const r::SwapchainHandle sc = d.create_swapchain(sd);
        JAGE_CHECK(w != 0 && sc.valid());
        if (!sc.valid()) return;
        std::vector<p::Event> events;
        const float blue[4] = {0, 0, 1, 1};
        const auto frames = [&](int count, std::uint32_t width, std::uint32_t height) {
            int right = 0;
            for (int i = 0; i < count; ++i) {
                const r::TextureHandle image = d.acquire_image(sc);
                if (!image.valid()) continue;
                const r::TextureDesc td = d.texture_desc(image);
                if (td.width == width && td.height == height) ++right;
                clear_image(d, image, blue);
                d.present(sc);
            }
            return right;
        };
        const auto window_is = [&](std::uint32_t width, std::uint32_t height) {
            std::uint32_t fw = 0, fh = 0;
            const std::int64_t start = p::monotonic_ns();
            while (p::monotonic_ns() - start < 3'000'000'000LL && (fw != width || fh != height)) {
                p::wait_events(0.02);
                (void)p::poll_events(events);
                p::framebuffer_size(w, fw, fh);
            }
            return fw == width && fh == height;
        };
        JAGE_CHECK(frames(4, 200, 120) == 4);
        p::set_window_size(w, 320, 180);
        JAGE_CHECK(window_is(320, 180));
        d.resize_swapchain(sc, 320, 180);
        JAGE_CHECK(frames(4, 320, 180) == 4);
        // no call after this one: the driver says that the surface changed, at the latest with the second present
        p::set_window_size(w, 260, 140);
        JAGE_CHECK(window_is(260, 140) && frames(6, 260, 140) >= 4);
        d.set_vsync_count(sc, 0);
        JAGE_CHECK(frames(4, 260, 140) == 4);
        p::show_window(w, false);
        (void)p::poll_events(events);
        JAGE_CHECK(frames(3, 260, 140) == 3);
        p::show_window(w, true);
        d.set_vsync_count(sc, 1);
        JAGE_CHECK(frames(3, 260, 140) == 3);
        d.destroy_swapchain(sc);
        d.wait_idle();
        JAGE_CHECK(vulkan_validation_messages(d) == 0);
        p::destroy_window(w);
    }
    p::shutdown();
    JAGE_CHECK(errors.errors() == 0);
}
#endif

// A swapchain image read back between its frame and its present (a screenshot, --test-scene-image) keeps the frame's pixels: only
// the frame's first barrier starts from UNDEFINED. A window of 0 x 0 builds no image.
JAGE_TEST(reference, vulkan_a_swapchain_image_read_before_its_present_keeps_the_frame) {
#if defined(JAGE_RHI_VULKAN)
    jage::core::ThreadErrorScope errors;
    {
        std::unique_ptr<r::Device> dev = vulkan_device();
        if (dev == nullptr) return;
        r::Device& d = *dev;
        const r::SwapchainHandle unsized = headless_swapchain(d, 0, 0);
        if (!unsized.valid()) return;
        JAGE_CHECK(!d.acquire_image(unsized).valid());
        d.destroy_swapchain(unsized);
        const r::SwapchainHandle sc = headless_swapchain(d, 64, 32);
        if (!sc.valid()) return;
        const r::TextureHandle image = d.acquire_image(sc);
        JAGE_CHECK(image.valid());
        if (!image.valid()) return;
        const r::TextureDesc td = d.texture_desc(image);
        JAGE_CHECK(td.width == 64 && td.height == 32 && (td.usage & r::TextureUsage::CopySource) != 0);
        const float red[4] = {1, 0, 0, 1};
        clear_image(d, image, red);
        const std::uint32_t pitch = r::texture_copy_pitch(64 * 4);
        r::BufferDesc bd;
        bd.size = static_cast<std::uint64_t>(pitch) * 32;
        bd.memory = r::MemoryKind::Readback;
        bd.usage = r::BufferUsage::CopyDest;
        bd.name = "swapchain-readback";
        const r::BufferHandle readback = d.create_buffer(bd);
        r::CommandList* cl = d.create_command_list(r::QueueType::Graphics, "swapchain-readback");
        cl->begin();
        const r::TextureBarrier to_copy[] = {{image, r::ResourceState::Present, r::ResourceState::CopySource}};
        cl->barrier(to_copy, {});
        cl->copy_texture_to_buffer(image, r::TextureRegion{}, readback, 0, pitch);
        const r::TextureBarrier back[] = {{image, r::ResourceState::CopySource, r::ResourceState::Present}};
        cl->barrier(back, {});
        cl->end();
        r::CommandList* lists[] = {cl};
        d.wait(r::QueueType::Graphics, d.submit(r::QueueType::Graphics, lists));
        d.destroy_command_list(cl);
        const auto* px = static_cast<const std::uint8_t*>(d.map(readback));
        JAGE_CHECK(px != nullptr);
        if (px != nullptr) {
            const bool bgra = td.format == r::Format::BGRA8Unorm || td.format == r::Format::BGRA8Srgb;
            const std::uint8_t* last = px + static_cast<std::size_t>(31) * pitch + 63 * 4;
            std::printf("    read back before the present: %u %u %u %u at the first pixel\n", px[0], px[1], px[2], px[3]);
            JAGE_CHECK(px[bgra ? 2 : 0] == 255 && px[1] == 0 && px[bgra ? 0 : 2] == 0 && last[bgra ? 2 : 0] == 255);
            d.unmap(readback);
        }
        r::VulkanDeviceReport report;
        JAGE_CHECK(r::vulkan_device_report(d, report));
        std::printf("    barriers out of UNDEFINED: %llu\n", static_cast<unsigned long long>(report.first_use_transitions));
        JAGE_CHECK(report.first_use_transitions == 1);
        d.present(sc);
        d.destroy(readback);
        d.destroy_swapchain(sc);
        d.wait_idle();
        JAGE_CHECK(vulkan_validation_messages(d) == 0);
    }
    JAGE_CHECK(errors.errors() == 0);
#else
    std::printf("    no Vulkan backend in this build: skipped\n");
#endif
}

// An image acquired and not presented (a frame whose graph failed) is the next acquire's again; a resize and a destroy with it
// pending wait for its semaphore, so no acquire's semaphore is destroyed in use or kept from the pool.
JAGE_TEST(reference, vulkan_an_acquire_without_a_present_is_reused_and_consumed) {
#if defined(JAGE_RHI_VULKAN)
    jage::core::ThreadErrorScope errors;
    {
        std::unique_ptr<r::Device> dev = vulkan_device();
        if (dev == nullptr) return;
        r::Device& d = *dev;
        const r::SwapchainHandle sc = headless_swapchain(d, 64, 32);
        if (!sc.valid()) return;
        r::VulkanDeviceReport before, after;
        JAGE_CHECK(r::vulkan_device_report(d, before));
        const r::TextureHandle first = d.acquire_image(sc);
        const r::TextureHandle again = d.acquire_image(sc);
        JAGE_CHECK(first.valid() && again.valid() && first == again);
        JAGE_CHECK(r::vulkan_device_report(d, after));
        std::printf("    images acquired for two acquires without a present: %llu\n", static_cast<unsigned long long>(after.images_acquired - before.images_acquired));
        JAGE_CHECK(after.images_acquired - before.images_acquired == 1);
        // the resize builds anew with the image still acquired; the new size draws and presents
        d.resize_swapchain(sc, 48, 24);
        const float blue[4] = {0, 0, 1, 1};
        for (int frame = 0; frame < 3; ++frame) {
            const r::TextureHandle image = d.acquire_image(sc);
            JAGE_CHECK(image.valid());
            if (!image.valid()) break;
            const r::TextureDesc td = d.texture_desc(image);
            JAGE_CHECK(td.width == 48 && td.height == 24);
            clear_image(d, image, blue);
            d.present(sc);
        }
        // destroyed with an acquire pending
        JAGE_CHECK(d.acquire_image(sc).valid());
        d.destroy_swapchain(sc);
        d.wait_idle();
        JAGE_CHECK(vulkan_validation_messages(d) == 0);
    }
    JAGE_CHECK(errors.errors() == 0);
#else
    std::printf("    no Vulkan backend in this build: skipped\n");
#endif
}

// Buffers and textures of every type the RHI makes come back byte for byte through uploads and copies, depth and 4-sample clears read back,
// samplers of every address mode are made, timestamps resolve, and small resources share the allocator's blocks.
JAGE_TEST(reference, vulkan_buffers_textures_and_samplers_round_trip_their_bytes) {
#if defined(JAGE_RHI_VULKAN)
    jage::core::ThreadErrorScope errors;
    {
        std::unique_ptr<r::Device> dev = vulkan_device();
        if (dev == nullptr) return;
        r::Device& d = *dev;
        const r::VulkanMemoryStats before = vulkan_memory(d);
        constexpr std::uint32_t kPitch = 256;
        constexpr std::uint64_t kBufferAt = 0, kTextureAt = 4096, kArrayAt = 12288, kVolumeAt = 14336, kDepthAt = 16384, kResolveAt = 20480, kReadbackBytes = 24576;
        const std::vector<std::uint8_t> buffer_bytes = byte_pattern(4096, 1);
        r::BufferDesc bd;
        bd.size = buffer_bytes.size();
        bd.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
        bd.name = "vk-device-buffer";
        const r::BufferHandle device_buffer = d.create_buffer(bd, buffer_bytes);
        r::BufferDesc rd;
        rd.size = kReadbackBytes;
        rd.memory = r::MemoryKind::Readback;
        rd.usage = r::BufferUsage::CopyDest;
        rd.name = "vk-readback";
        const r::BufferHandle readback = d.create_buffer(rd);
        // a 2D texture from its initial bytes
        const std::vector<std::uint8_t> texels = byte_pattern(64 * 32 * 4, 2);
        r::TextureDesc td;
        td.width = 64;
        td.height = 32;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource;
        td.name = "vk-texture";
        const r::TextureHandle texture = d.create_texture(td, texels);
        // mip 1 of layer 1 of an array written from an upload buffer, then copied into a texture of its own
        r::TextureDesc ad;
        ad.type = r::TextureType::Texture2DArray;
        ad.format = r::Format::RGBA16Float;
        ad.width = ad.height = 16;
        ad.mips = 3;
        ad.layers = 2;
        ad.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        ad.name = "vk-array";
        const r::TextureHandle array = d.create_texture(ad);
        const std::vector<std::uint8_t> mip_rows = byte_pattern(8 * 8 * 8, 3);
        std::vector<std::uint8_t> staged(static_cast<std::size_t>(kPitch) * 8, 0);
        for (std::size_t y = 0; y < 8; ++y) std::memcpy(staged.data() + y * kPitch, mip_rows.data() + y * 64, 64);
        r::BufferDesc ud;
        ud.size = staged.size();
        ud.memory = r::MemoryKind::Upload;
        ud.usage = r::BufferUsage::CopySource;
        ud.name = "vk-upload";
        const r::BufferHandle upload = d.create_buffer(ud, staged);
        r::TextureDesc cd;
        cd.format = r::Format::RGBA16Float;
        cd.width = cd.height = 8;
        cd.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        cd.name = "vk-array-copy";
        const r::TextureHandle array_copy = d.create_texture(cd);
        // a 3D texture from the bytes of all its slices, slice 2 read back
        const std::vector<std::uint8_t> volume_bytes = byte_pattern(8 * 8 * 4 * 4, 4);
        r::TextureDesc vd;
        vd.type = r::TextureType::Texture3D;
        vd.format = r::Format::R32Float;
        vd.width = vd.height = 8;
        vd.depth = 4;
        vd.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource;
        vd.name = "vk-volume";
        const r::TextureHandle volume = d.create_texture(vd, volume_bytes);
        r::TextureDesc cube;
        cube.type = r::TextureType::TextureCube;
        cube.width = cube.height = 8;
        cube.mips = 4;
        cube.name = "vk-cube";
        const r::TextureHandle cube_texture = d.create_texture(cube);
        // a depth target cleared to 0.25 and a 4-sample target cleared and resolved
        const r::Format depth_format = d.supports_format(r::Format::D32Float, r::TextureUsage::DepthStencil) ? r::Format::D32Float : r::Format::D16Unorm;
        r::TextureDesc dd;
        dd.format = depth_format;
        dd.width = dd.height = 16;
        dd.usage = r::TextureUsage::DepthStencil | r::TextureUsage::CopySource;
        dd.name = "vk-depth";
        const r::TextureHandle depth = d.create_texture(dd);
        r::TextureDesc md;
        md.width = md.height = 16;
        md.samples = 4;
        md.usage = r::TextureUsage::RenderTarget;
        md.name = "vk-msaa";
        const r::TextureHandle msaa = d.create_texture(md);
        r::TextureDesc sd;
        sd.width = sd.height = 16;
        sd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        sd.name = "vk-resolve";
        const r::TextureHandle resolve = d.create_texture(sd);
        const r::QueryPoolHandle timestamps = d.create_query_pool(2);
        JAGE_CHECK(device_buffer.valid() && readback.valid() && texture.valid() && array.valid() && upload.valid() && array_copy.valid() && volume.valid() && cube_texture.valid());
        JAGE_CHECK(depth.valid() && msaa.valid() && resolve.valid() && timestamps.valid());

        d.begin_frame();
        r::CommandList* cl = d.create_command_list(r::QueueType::Graphics, "vk-round-trip");
        JAGE_CHECK(cl != nullptr);
        if (cl == nullptr) return;
        cl->begin();
        const r::TextureBarrier start[] = {{texture, r::ResourceState::CopyDest, r::ResourceState::CopySource}, {array, r::ResourceState::Common, r::ResourceState::CopyDest},
                                           {array_copy, r::ResourceState::Common, r::ResourceState::CopyDest}, {volume, r::ResourceState::CopyDest, r::ResourceState::CopySource},
                                           {depth, r::ResourceState::Common, r::ResourceState::DepthWrite}, {msaa, r::ResourceState::Undefined, r::ResourceState::RenderTarget},
                                           {resolve, r::ResourceState::Common, r::ResourceState::RenderTarget}};
        cl->barrier(start, {});
        cl->copy_buffer(device_buffer, 0, readback, kBufferAt, buffer_bytes.size());
        cl->copy_texture_to_buffer(texture, r::TextureRegion{}, readback, kTextureAt, kPitch);
        r::TextureRegion mip1;
        mip1.mip = 1;
        mip1.layer = 1;
        cl->copy_buffer_to_texture(upload, 0, kPitch, array, mip1);
        const r::TextureBarrier array_read[] = {{array, r::ResourceState::CopyDest, r::ResourceState::CopySource}};
        cl->barrier(array_read, {});
        cl->copy_texture(array, mip1, array_copy, r::TextureRegion{});
        const r::TextureBarrier copy_read[] = {{array_copy, r::ResourceState::CopyDest, r::ResourceState::CopySource}};
        cl->barrier(copy_read, {});
        cl->copy_texture_to_buffer(array_copy, r::TextureRegion{}, readback, kArrayAt, kPitch);
        r::TextureRegion slice2;
        slice2.z = 2;
        cl->copy_texture_to_buffer(volume, slice2, readback, kVolumeAt, kPitch);
        r::RenderPassDesc dp;
        dp.name = "vk-depth-clear";
        dp.depth.texture = depth;
        dp.depth.clear_depth = 0.25f;
        cl->begin_render_pass(dp);
        cl->end_render_pass();
        r::RenderPassDesc mp;
        mp.name = "vk-msaa-clear";
        mp.color_count = 1;
        mp.colors[0].texture = msaa;
        mp.colors[0].resolve = resolve;
        mp.colors[0].store = r::StoreOp::DontCare;
        const float clear[4] = {64.0f / 255.0f, 128.0f / 255.0f, 192.0f / 255.0f, 1.0f};
        std::memcpy(mp.colors[0].clear, clear, sizeof clear);
        mp.timestamps = timestamps;
        mp.timestamp_begin = 0;
        mp.timestamp_end = 1;
        cl->begin_render_pass(mp);
        cl->end_render_pass();
        const r::TextureBarrier to_copy[] = {{depth, r::ResourceState::DepthWrite, r::ResourceState::CopySource}, {resolve, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
        cl->barrier(to_copy, {});
        cl->copy_texture_to_buffer(depth, r::TextureRegion{}, readback, kDepthAt, kPitch);
        cl->copy_texture_to_buffer(resolve, r::TextureRegion{}, readback, kResolveAt, kPitch);
        cl->end();
        r::CommandList* lists[] = {cl};
        d.wait(r::QueueType::Graphics, d.submit(r::QueueType::Graphics, lists));
        const auto* got = static_cast<const std::uint8_t*>(d.map(readback));
        JAGE_CHECK(got != nullptr);
        if (got != nullptr) {
            JAGE_CHECK(std::memcmp(got + kBufferAt, buffer_bytes.data(), buffer_bytes.size()) == 0);
            JAGE_CHECK(rows_equal(got + kTextureAt, texels, 64 * 4, kPitch, 32));
            JAGE_CHECK(rows_equal(got + kArrayAt, mip_rows, 8 * 8, kPitch, 8));
            JAGE_CHECK(rows_equal(got + kVolumeAt, std::span<const std::uint8_t>(volume_bytes).subspan(2 * 8 * 8 * 4), 8 * 4, kPitch, 8));
            bool depth_ok = true, resolve_ok = true;
            for (std::uint32_t y = 0; y < 16; ++y)
                for (std::uint32_t x = 0; x < 16; ++x) {
                    const std::uint8_t* dp_texel = got + kDepthAt + static_cast<std::size_t>(y) * kPitch;
                    if (depth_format == r::Format::D32Float) { float v = 0; std::memcpy(&v, dp_texel + x * 4, 4); depth_ok = depth_ok && v == 0.25f; }
                    else { std::uint16_t v = 0; std::memcpy(&v, dp_texel + x * 2, 2); depth_ok = depth_ok && v >= 16383 && v <= 16384; }
                    const std::uint8_t* px = got + kResolveAt + static_cast<std::size_t>(y) * kPitch + x * 4;
                    resolve_ok = resolve_ok && px[0] == 64 && px[1] == 128 && px[2] == 192 && px[3] == 255;
                }
            JAGE_CHECK(depth_ok);
            JAGE_CHECK(resolve_ok);
        }
        d.unmap(readback);
        std::uint64_t ns[2] = {};
        const bool resolved = d.resolve_timestamps(timestamps, ns);
        if (resolved) std::printf("    the 4-sample pass took %llu ns\n", static_cast<unsigned long long>(ns[1] - ns[0]));
        JAGE_CHECK(!d.capabilities().timestamps || (resolved && ns[0] != 0 && ns[1] >= ns[0]));
        d.end_frame();
        // samplers of every address mode, with and without comparison and anisotropy
        const r::AddressMode modes[] = {r::AddressMode::Repeat, r::AddressMode::MirrorRepeat, r::AddressMode::ClampToEdge, r::AddressMode::ClampToBorder, r::AddressMode::MirrorOnce};
        std::vector<r::SamplerHandle> samplers;
        for (const r::AddressMode m : modes)
            for (int variant = 0; variant < 4; ++variant) {
                r::SamplerDesc s;
                s.u = s.v = s.w = m;
                s.compare = (variant & 1) != 0;
                s.max_anisotropy = (variant & 2) != 0 ? 16.0f : 1.0f;
                s.mip_lod_bias = variant == 3 ? 2.5f : 0.0f;
                s.min = s.mag = variant == 0 ? r::Filter::Nearest : r::Filter::Linear;
                s.name = "vk-sampler";
                samplers.push_back(d.create_sampler(s));
                JAGE_CHECK(samplers.back().valid());
            }
        // small resources share the allocator's blocks: 64 buffers and 16 textures take at most one new block each kind
        const r::VulkanMemoryStats loaded = vulkan_memory(d);
        std::vector<r::BufferHandle> small_buffers;
        std::vector<r::TextureHandle> small_textures;
        for (int i = 0; i < 64; ++i) { r::BufferDesc b; b.size = 4096; b.memory = r::MemoryKind::Upload; b.usage = r::BufferUsage::Vertex; b.name = "vk-small"; small_buffers.push_back(d.create_buffer(b)); }
        for (int i = 0; i < 16; ++i) { r::TextureDesc t; t.width = t.height = 16; t.name = "vk-small"; small_textures.push_back(d.create_texture(t)); }
        const r::VulkanMemoryStats many = vulkan_memory(d);
        std::printf("    memory: %u objects and %u ranges before, %u and %u with 80 more resources, %u blocks of %llu MiB together\n", loaded.device_memories, loaded.ranges, many.device_memories,
                    many.ranges, many.blocks, static_cast<unsigned long long>(many.block_bytes >> 20));
        JAGE_CHECK(many.ranges == loaded.ranges + 80 && many.device_memories <= loaded.device_memories + 2);
        for (const r::BufferHandle b : small_buffers) d.destroy(b);
        for (const r::TextureHandle t : small_textures) d.destroy(t);
        for (const r::SamplerHandle s : samplers) d.destroy(s);
        for (const r::TextureHandle t : {texture, array, array_copy, volume, cube_texture, depth, msaa, resolve}) d.destroy(t);
        for (const r::BufferHandle b : {device_buffer, readback, upload}) d.destroy(b);
        d.destroy(timestamps);
        d.destroy_command_list(cl);
        for (std::uint32_t f = 0; f <= d.frames_in_flight(); ++f) { d.begin_frame(); d.end_frame(); }
        d.begin_frame();
        const r::VulkanMemoryStats after = vulkan_memory(d);
        std::printf("    memory after the release: %u objects, %u ranges\n", after.device_memories, after.ranges);
        JAGE_CHECK(after.ranges == before.ranges && after.device_memories <= before.device_memories + 4);  // one empty block kept per memory type and kind
        d.end_frame();
        JAGE_CHECK(vulkan_validation_messages(d) == 0);
    }
    if (errors.errors() != 0) std::printf("    %llu rhi errors, the first: %.*s\n", static_cast<unsigned long long>(errors.errors()), static_cast<int>(errors.first_error().size()), errors.first_error().data());
    JAGE_CHECK(errors.errors() == 0);
#else
    std::printf("    no Vulkan backend in this build: skipped\n");
#endif
}

// The SPIR-V of 45.1 for every reference shader becomes a Vulkan shader module the validation layer accepts.
JAGE_TEST(reference, vulkan_takes_the_spirv_of_every_reference_shader) {
    jage::core::ThreadErrorScope errors;
    {
        std::unique_ptr<r::Device> dev = vulkan_device();
        if (dev == nullptr) return;
        JAGE_CHECK(dev->capabilities().shader_code == r::ShaderCode::Spirv);
        struct Entry { const char* file; const char* entry; r::ShaderStage stage; };
        const Entry entries[] = {{"flat.slang", "vsMain", r::ShaderStage::Vertex}, {"flat.slang", "fsMain", r::ShaderStage::Fragment}, {"textured.slang", "vsMain", r::ShaderStage::Vertex},
                                 {"textured.slang", "fsMain", r::ShaderStage::Fragment}, {"compute.slang", "csMain", r::ShaderStage::Compute}};
        const std::string rhi_lib = p::join(jage::shaders::engine_library_path(), "rhi");
        for (const Entry& e : entries) {
            jage::shaders::CompileRequest req;
            req.source_path = p::join(rhi_lib, e.file);
            req.search_paths.push_back(rhi_lib);
            req.entry = e.entry;
            req.stage = e.stage == r::ShaderStage::Vertex ? jage::shaders::Stage::Vertex : e.stage == r::ShaderStage::Fragment ? jage::shaders::Stage::Fragment : jage::shaders::Stage::Compute;
            req.target = r::shader_target(*dev);
            const jage::shaders::CompileResult res = jage::shaders::compile(req);
            if (!res.ok) std::printf("    %s %s: %s\n", e.file, e.entry, res.diagnostics.c_str());
            JAGE_CHECK(res.ok);
            if (!res.ok) continue;
            r::ShaderDesc sd;
            sd.stage = e.stage;
            sd.code = res.code;
            sd.entry = e.entry;
            sd.code_hash = res.key;
            sd.name = e.file;
            JAGE_CHECK(dev->create_shader(sd) != nullptr);
        }
        JAGE_CHECK(vulkan_validation_messages(*dev) == 0);
    }
    if (errors.errors() != 0) std::printf("    %llu rhi errors, the first: %.*s\n", static_cast<unsigned long long>(errors.errors()), static_cast<int>(errors.first_error().size()), errors.first_error().data());
    JAGE_CHECK(errors.errors() == 0);
}

// A barrier that names a wrong layout reaches the rhi channel and the count: zero messages above means the layer looked and found nothing.
JAGE_TEST(reference, vulkan_validation_messages_reach_the_rhi_channel) {
#if defined(JAGE_RHI_VULKAN)
    const jage::test::ValidationMessagesExpected provoked;
    std::unique_ptr<r::Device> dev = vulkan_device();
    if (dev == nullptr) return;
    r::VulkanDeviceReport report;
    JAGE_CHECK(r::vulkan_device_report(*dev, report));
    if (!report.validation_layer) { std::printf("    no validation layer: skipped\n"); return; }
    jage::core::ThreadErrorScope errors;
    r::TextureDesc td;
    td.width = td.height = 4;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource;
    td.name = "vk-wrong-layout";
    const r::TextureHandle t = dev->create_texture(td);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "vk-wrong-layout");
    cl->begin();
    // the texture is in Common (the general layout), the barrier claims ShaderRead
    const r::TextureBarrier wrong[] = {{t, r::ResourceState::ShaderRead, r::ResourceState::CopySource}};
    cl->barrier(wrong, {});
    cl->end();
    r::CommandList* lists[] = {cl};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    const std::uint64_t messages = vulkan_validation_messages(*dev);
    std::printf("    %llu rhi errors, the first: %.*s\n", static_cast<unsigned long long>(errors.errors()), static_cast<int>(errors.first_error().size()), errors.first_error().data());
    JAGE_CHECK(messages >= 1 && errors.errors() >= 1 && errors.first_error().find("vulkan validation") != std::string_view::npos);
    dev->destroy_command_list(cl);
    dev->destroy(t);
#else
    std::printf("    no Vulkan backend in this build: skipped\n");
#endif
}

// Bug: two render passes on one target overlapped on a Mali GPU (the environment chain's passes, each loading the atlas); each
// pass records a dependency on the attachment writes before it, and the synchronization validation finds no hazard.
JAGE_TEST(reference, vulkan_two_render_passes_on_one_target_run_in_order_under_synchronization_validation) {
#if defined(JAGE_RHI_VULKAN)
    JAGE_CHECK(p::set_env("VK_KHRONOS_VALIDATION_VALIDATE_SYNC", "true"));
    std::unique_ptr<r::Device> dev = vulkan_device();
    JAGE_CHECK(p::set_env("VK_KHRONOS_VALIDATION_VALIDATE_SYNC", "false"));
    if (dev == nullptr) return;
    r::TextureDesc td;
    td.width = td.height = 8;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::RenderTarget;
    td.name = "vk-two-passes";
    const r::TextureHandle t = dev->create_texture(td);
    r::VulkanDeviceReport before, after;
    JAGE_CHECK(r::vulkan_device_report(*dev, before));
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "vk-two-passes");
    cl->begin();
    const r::TextureBarrier to_target[] = {{t, r::ResourceState::Common, r::ResourceState::RenderTarget}};
    cl->barrier(to_target, {});
    for (int pass = 0; pass < 2; ++pass) {
        r::RenderPassDesc rp;
        rp.color_count = 1;
        rp.colors[0].texture = t;
        rp.colors[0].load = pass == 0 ? r::LoadOp::Clear : r::LoadOp::Load;
        rp.colors[0].store = r::StoreOp::Store;
        rp.colors[0].clear[0] = 1.0f; rp.colors[0].clear[3] = 1.0f;
        cl->begin_render_pass(rp);
        cl->end_render_pass();
    }
    // no read-back: a buffer may reuse the creation upload's staging range, whose host wait the layer of Ubuntu 24.04 does not see (manual 08)
    cl->end();
    r::CommandList* lists[] = {cl};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    JAGE_CHECK(r::vulkan_device_report(*dev, after));
    std::printf("    pass dependencies recorded: %llu\n", static_cast<unsigned long long>(after.pass_dependencies - before.pass_dependencies));
    JAGE_CHECK(after.pass_dependencies - before.pass_dependencies == 2);
    JAGE_CHECK(vulkan_validation_messages(*dev) == 0);
    dev->destroy_command_list(cl);
    dev->destroy(t);
#else
    std::printf("    no Vulkan backend in this build: skipped\n");
#endif
}

// The suites that run on the Vulkan device end with its validation layer's count; the CLI runs of pipelinecache run without the layer.
JAGE_TEST(lists, ran_without_a_vulkan_validation_message) { no_vulkan_validation_message(); }
JAGE_TEST(completions, ran_without_a_vulkan_validation_message) { no_vulkan_validation_message(); }
JAGE_TEST(archive, ran_without_a_vulkan_validation_message) { no_vulkan_validation_message(); }
JAGE_TEST(pipelinecache, ran_without_a_vulkan_validation_message) { no_vulkan_validation_message(); }

// Acceptance (manual 08, "Transient attachments"): a 4-sample colour and a depth target that never leave their pass clear, resolve and
// read back as plain ones; where the device has tile memory for them they reserve their size and commit less (Metal makes them plain).
namespace {
void transient_round(r::Device& d) {
    const r::Format depth_format = d.supports_format(r::Format::D32Float, r::TextureUsage::DepthStencil) ? r::Format::D32Float : r::Format::D16Unorm;
    const std::uint32_t samples = r::supported_samples(d.capabilities(), 4);
    r::TextureDesc md;
    md.width = md.height = 64;
    md.samples = samples;
    md.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Transient;
    md.name = "transient-colour";
    r::TextureDesc dd = md;
    dd.format = depth_format;
    dd.usage = r::TextureUsage::DepthStencil | r::TextureUsage::Transient;
    dd.name = "transient-depth";
    r::TextureDesc sd;
    sd.width = sd.height = 64;
    sd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    sd.name = "transient-resolve";
    const r::TextureHandle colour = d.create_texture(md), depth = d.create_texture(dd), resolve = d.create_texture(sd);
    const std::uint32_t pitch = r::texture_copy_pitch(64 * 4);
    r::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(pitch) * 64;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle readback = d.create_buffer(rb);
    JAGE_CHECK(colour.valid() && depth.valid() && resolve.valid() && readback.valid());
    if (!colour.valid() || !depth.valid() || !resolve.valid() || !readback.valid()) return;
    d.begin_frame();
    r::CommandList* cl = d.create_command_list(r::QueueType::Graphics, "transient");
    cl->begin();
    const r::TextureBarrier start[] = {{colour, r::ResourceState::Common, r::ResourceState::RenderTarget}, {depth, r::ResourceState::Common, r::ResourceState::DepthWrite},
                                       {resolve, r::ResourceState::Common, r::ResourceState::RenderTarget}};
    cl->barrier(start, {});
    r::RenderPassDesc p;
    p.name = "transient-clear";
    p.color_count = 1;
    p.colors[0].texture = colour;
    p.colors[0].resolve = samples > 1 ? resolve : r::TextureHandle{};
    p.colors[0].store = samples > 1 ? r::StoreOp::DontCare : r::StoreOp::Store;
    const float clear[4] = {64.0f / 255.0f, 128.0f / 255.0f, 192.0f / 255.0f, 1.0f};
    std::memcpy(p.colors[0].clear, clear, sizeof clear);
    p.depth.texture = depth;
    p.depth.store = r::StoreOp::DontCare;
    cl->begin_render_pass(p);
    cl->end_render_pass();
    const r::TextureBarrier read[] = {{resolve, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
    cl->barrier(read, {});
    cl->copy_texture_to_buffer(resolve, r::TextureRegion{}, readback, 0, pitch);
    cl->end();
    r::CommandList* lists[] = {cl};
    d.wait(r::QueueType::Graphics, d.submit(r::QueueType::Graphics, lists));
    d.destroy_command_list(cl);
    d.end_frame();
    std::size_t off = 0;
    if (samples > 1) {
        const auto* bytes = static_cast<const std::uint8_t*>(d.map(readback));
        JAGE_CHECK(bytes != nullptr);
        for (std::uint32_t y = 0; y < 64 && bytes != nullptr; ++y)
            for (std::uint32_t x = 0; x < 64; ++x) {
                const std::uint8_t* px = bytes + static_cast<std::size_t>(y) * pitch + x * 4u;
                if (std::abs(px[0] - 64) > 1 || std::abs(px[1] - 128) > 1 || std::abs(px[2] - 192) > 1 || px[3] != 255) ++off;
            }
        d.unmap(readback);
    }
    JAGE_CHECK(off == 0);
    std::uint64_t reserved = 0, committed = 0;
    for (const r::MemoryUse& u : d.memory_by_name()) if (u.name == "transient-colour" || u.name == "transient-depth") { reserved += u.transient_reserved; committed += u.bytes; }
    std::printf("    %s, %u samples, transient attachments %d: %llu bytes reserved, %llu committed\n", std::string(r::backend_name(d.capabilities().backend)).c_str(), samples,
                d.capabilities().transient_attachments, static_cast<unsigned long long>(reserved), static_cast<unsigned long long>(committed));
    if (d.capabilities().transient_attachments) JAGE_CHECK(reserved > 0 && committed < reserved);
    if (d.capabilities().backend == r::Backend::Metal) JAGE_CHECK(!d.capabilities().transient_attachments && reserved == 0 && committed > 0);
    d.wait_idle();
    d.destroy(colour);
    d.destroy(depth);
    d.destroy(resolve);
    d.destroy(readback);
}
}  // namespace

JAGE_TEST(reference, transient_attachments_resolve_like_plain_ones_and_commit_less_than_they_reserve) {
    {
        jage::core::ThreadErrorScope errors;
        if (std::unique_ptr<r::Device> dev = r::create_device(r::DeviceDesc{}); dev && dev->capabilities().backend != r::Backend::Null) transient_round(*dev);
        else (void)jage::test::require_graphics_device(false, "the native round of transient attachments");
        JAGE_CHECK(errors.errors() == 0);
    }
    // under the Vulkan validation layer as well: lavapipe and desktop GPUs take the plain path, tile GPUs the lazy one
    const std::vector<r::Backend> here = r::available_backends();
    const bool vulkan_here = std::find(here.begin(), here.end(), r::Backend::Vulkan) != here.end();
    jage::core::ThreadErrorScope errors;
    std::unique_ptr<r::Device> vk = vulkan_device();
    if (vk) {
        transient_round(*vk);
        JAGE_CHECK(vulkan_validation_messages(*vk) == 0);
    }
    // the one error a machine without a Vulkan loader or driver gives when the test asks for it by name
    const bool only_the_refusal = !vulkan_here && vk == nullptr && errors.errors() == 1 && errors.first_error().starts_with("the requested backend is not available on this machine");
    JAGE_CHECK(errors.errors() == 0 || only_the_refusal);
}

JAGE_TEST(reference, a_draw_with_a_count_draws_its_range_and_nothing_before_or_after_it) {
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr || !dev->capabilities().draw_count) { std::printf("    no device with draw counts: skipped\n"); return; }
    std::vector<std::uint8_t> counted, direct;
    std::string error;
    const bool ran = r::draw_count_images(*dev, counted, direct, error);
    if (!ran) std::printf("    %s\n", error.c_str());
    std::size_t lit = 0;
    for (std::size_t i = 1; i < direct.size(); i += 4) lit += direct[i] != 0 ? 1u : 0u;
    std::printf("    %s: %zu of %zu pixels lit by the three triangles, counted image %s\n", std::string(r::backend_name(dev->capabilities().backend)).c_str(), lit, direct.size() / 4, counted == direct ? "equal" : "different");
    JAGE_CHECK(ran && lit > 0 && counted == direct);
}

// A cutout edge at 4 samples: with alpha to coverage the resolve leaves grey between black and white, without it every pixel is one or the other.
JAGE_TEST(reference, alpha_to_coverage_softens_a_cutout_edge_under_msaa_4x) {
    std::unique_ptr<r::Device> dev = r::create_device(suite_desc());
    if (dev == nullptr || dev->capabilities().backend == r::Backend::Null) { (void)jage::test::require_graphics_device(false, "this case's rendering"); return; }
    std::vector<std::uint8_t> soft, hard;
    std::string error;
    const bool ran = r::alpha_coverage_image(*dev, true, soft, error) && r::alpha_coverage_image(*dev, false, hard, error);
    if (!ran) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ran);
    if (!ran) return;
    const auto between = [](const std::vector<std::uint8_t>& image) {
        std::size_t n = 0;
        for (std::size_t i = 0; i < image.size(); i += 4) n += image[i] != 0 && image[i] != 255 ? 1u : 0u;
        return n;
    };
    const std::size_t soft_between = between(soft), hard_between = between(hard);
    std::printf("    %s: %zu pixels between black and white with alpha to coverage, %zu without\n", std::string(r::backend_name(dev->capabilities().backend)).c_str(), soft_between, hard_between);
    JAGE_CHECK(soft_between > 0 && hard_between == 0);
    // both resolves in one file, the covered one on top
    std::vector<std::uint8_t> both = soft, ref;
    both.insert(both.end(), hard.begin(), hard.end());
    std::string dir;
    JAGE_CHECK(p::get_env("JAGE_RHI_REFERENCE_DIR", dir));
    const std::string file = p::join(dir, "alpha-to-coverage" + std::string(r::reference_suffix(dev->capabilities().backend)) + ".rgba");
    const bool owns = dev->capabilities().backend == r::Backend::Metal || !r::reference_suffix(dev->capabilities().backend).empty();
    if (!jage::test::load_reference(file, both, ref, owns)) return;
    const r::Backend backend = dev->capabilities().backend;
    const bool hardware_vs_software_ref = !dev->capabilities().software && (backend == r::Backend::D3D12 || backend == r::Backend::Vulkan);
    if (!hardware_vs_software_ref) {
        const std::size_t diff = r::compare_reference(both, ref, 1);
        if (diff != 0) { std::printf("    %s\n", r::describe_difference(both, ref, 64).c_str()); jage::test::keep_actual(file, both); }
        JAGE_CHECK(diff == 0);
    } else {
        // D3D12 and Vulkan store WARP and lavapipe references; hardware GPUs use vendor-specific 2x2 A2C dithering in the ramp (x 24..39, y 0..7) within one 4x sample (64).
        std::size_t outside_diff = 0, ramp_over_sample = 0, ramp_dithered = 0;
        int worst_ramp = 0;
        bool has_q1 = false, has_q2 = false, has_q3 = false;
        std::uint32_t left_sum = 0, right_sum = 0;
        for (std::size_t y = 0; y < 16; ++y) {
            for (std::size_t x = 0; x < 64; ++x) {
                const std::size_t i = (y * 64 + x) * 4;
                const bool in_ramp = y < 8 && x >= 24 && x < 40;
                int pixel_delta = 0;
                for (std::size_t c = 0; c < 4; ++c) {
                    const int d = std::abs(static_cast<int>(both[i + c]) - static_cast<int>(ref[i + c]));
                    if (d > pixel_delta) pixel_delta = d;
                }
                if (!in_ramp) {
                    if (pixel_delta > 1) ++outside_diff;
                } else {
                    if (pixel_delta > 1) ++ramp_dithered;
                    if (pixel_delta > worst_ramp) worst_ramp = pixel_delta;
                    if (pixel_delta > 64) ++ramp_over_sample;
                    const int rval = both[i];
                    if (std::abs(rval - 64) <= 1) has_q1 = true;
                    if (std::abs(rval - 128) <= 1) has_q2 = true;
                    if (std::abs(rval - 191) <= 1) has_q3 = true;
                    if (x < 32) left_sum += static_cast<std::uint32_t>(rval); else right_sum += static_cast<std::uint32_t>(rval);
                }
            }
        }
        std::printf("    hardware adapter against software reference: %zu ramp pixels dithered (worst delta %d, >64: %zu), outside ramp %zu\n",
                    ramp_dithered, worst_ramp, ramp_over_sample, outside_diff);
        if (outside_diff != 0 || ramp_over_sample != 0 || !has_q1 || !has_q2 || !has_q3 || left_sum >= right_sum) {
            std::printf("    %s\n", r::describe_difference(both, ref, 64).c_str());
            jage::test::keep_actual(file, both);
        }
        JAGE_CHECK(outside_diff == 0 && ramp_over_sample == 0 && has_q1 && has_q2 && has_q3 && left_sum < right_sum);
    }
}

#if defined(_WIN32)
namespace {
std::string g_removal_log;
void collect_removal(const jage::core::Diagnostic& d, void*) {
    if (d.severity < jage::core::Severity::Error) return;
    g_removal_log += std::string(d.message) + "\n";
    std::printf("    [rhi] %.*s\n", static_cast<int>(d.message.size()), d.message.data());
}
}  // namespace
#endif

// D3D12's GPU-based validation ends the process at an event on a copy list: under it such a list records none, and every queue's marked list submits clean.
JAGE_TEST(reference, a_marked_list_of_every_queue_submits_under_d3d12_gpu_based_validation) {
#if defined(_WIN32)
    const r::ValidationCount before = r::validation_count_in_process();
    r::DeviceDesc dd;
    dd.backend = r::Backend::D3D12;
    dd.prefer_native = false;
    dd.validation = true;
    dd.gpu_validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "markers under GPU-based validation");
    if (dev == nullptr) return;
    if (r::validation_count_in_process().gpu_devices == before.gpu_devices) { std::printf("    no GPU-based validation here: not checked\n"); return; }
    const r::QueueType queues[] = {r::QueueType::Graphics, r::QueueType::Compute, r::QueueType::Copy};
    for (const r::QueueType queue : queues) {
        r::CommandList* list = dev->create_command_list(queue, "marked");
        JAGE_CHECK(list != nullptr);
        if (list == nullptr) return;
        list->begin();
        list->push_marker("marked-pass");
        list->pop_marker();
        list->end();
        r::CommandList* const lists[] = {list};
        dev->wait(queue, dev->submit(queue, lists));
    }
    dev->wait_idle();
    const std::uint64_t messages = r::validation_count_in_process().messages - before.messages;
    std::printf("    d3d12: %llu validation messages over three marked lists, GPU-based validation on\n", static_cast<unsigned long long>(messages));
    JAGE_CHECK(messages == 0 && dev->lost_reason().empty());
#else
    std::printf("    D3D12 only: skipped\n");
#endif
}

#if defined(_WIN32)
JAGE_TEST(reference, an_unsignalled_d3d12_fence_ends_wait_and_wait_idle_with_device_loss) {
    constexpr auto queue = r::QueueType::Graphics;
    for (bool idle : {false, true}) {
        r::DeviceDesc dd;
        dd.backend = r::Backend::D3D12;
        dd.prefer_native = false;
        auto dev = jage::test::create_native_device(dd, "D3D12 stalled fence");
        if (!dev) return;
        dev->wait_idle();
        g_removal_log.clear();
        jage::core::set_diagnostic_sink(&collect_removal, nullptr);
        r::d3d12_faults::fail_next_signal();
        const auto value = dev->submit(queue, {});
        JAGE_CHECK(dev->completed_value(queue) < value);
        static std::atomic<std::int64_t> awake{0};
        if (!idle) {
            r::d3d12_faults::fail_next_signal();
            JAGE_CHECK(dev->submit(queue, {}) > value);
            awake.store(0);
            jage::platform::backend::set_sleep_clocks(nullptr, []() noexcept { return awake.load(); });
        }
        const jage::test::HangDeadline deadline(10.0);
        std::atomic<bool> returned{false};
        std::thread rescue([&] {
            const jage::test::HangDeadline asleep(1.5);
            while (deadline.open() && !returned.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                if (!idle && !asleep.open()) awake.fetch_add(10'000'000);
            }
            if (!returned.load()) (void)dev->submit(queue, {});
        });
        if (idle) dev->wait_idle();
        else dev->wait(queue, value);
        returned.store(true);
        rescue.join();
        if (!idle) {
            jage::platform::backend::set_sleep_clocks(nullptr, nullptr);
            JAGE_CHECK(awake.load() >= 1'000'000'000);
        }
        JAGE_CHECK(deadline.open());
        const auto reason = dev->lost_reason();
        JAGE_CHECK(reason.find("no progress") != std::string::npos && dev->gpu_errors() == 1);
        JAGE_CHECK(g_removal_log.find("no progress") != std::string::npos);
        dev->wait_idle();
        JAGE_CHECK(dev->lost_reason() == reason);
        jage::test::install_sink();
    }
}
#endif

#if defined(_WIN32)
namespace {
std::string g_given_up_log;
void collect_given_up(const jage::core::Diagnostic& d, void*) {
    if (d.severity < jage::core::Severity::Warning) return;
    g_given_up_log += std::string(d.message) + "\n";
    std::printf("    [rhi] %.*s\n", static_cast<int>(d.message.size()), d.message.data());
}
r::DeviceDesc software_d3d12(bool validation) {
    r::DeviceDesc dd;
    dd.backend = r::Backend::D3D12;
    dd.prefer_native = false;
    dd.software_adapter = true;
    dd.validation = validation;
    return dd;
}
// The wait in which the device is given up, inside a probe, and a probe after it on the same adapter.
std::function<void()> g_gives_up;
bool gives_the_device_up() { g_gives_up(); return true; }
bool draws_after_the_loss() {
    r::DeviceDesc dd;
    dd.software_adapter = true;
    const std::unique_ptr<r::Device> dev = r::create_device(dd);
    return dev != nullptr && dev->capabilities().backend == r::Backend::Null;
}
// Ends a program that stands: the test after it reads its exit code 3.
struct EndsAStand {
    std::atomic<bool> passed{false};
    std::thread watch{[this] {
        const jage::test::HangDeadline deadline(60.0);
        while (deadline.open() && !passed.load()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (passed.load()) return;
        std::printf("    stood for 60 s\n");
        std::fflush(stdout);
        std::_Exit(3);
    }};
    ~EndsAStand() {
        passed.store(true);
        watch.join();
    }
};
}  // namespace

// The program of the next test, only when that starts it: one long dispatch on the software adapter, never on a card.
JAGE_TEST(given_up_child, ends_its_devices_while_the_dispatch_runs) {
    std::string form;
    if (!p::get_env("JAGE_GIVEN_UP_FORM", form)) return;
    const EndsAStand guard;
    const r::DeviceDesc dd = software_d3d12(form == "validation");
    // two devices on one adapter: D3D12 hands both the one ID3D12Device of the process
    std::unique_ptr<r::Device> dev = r::create_device(dd), twin = r::create_device(dd);
    const bool software = dev != nullptr && twin != nullptr && dev->capabilities().software && twin->capabilities().software;
    JAGE_CHECK(software);
    if (!software) return;
    OrderingShader cs;
    JAGE_CHECK(compile_ordering(*dev, "csSlow", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    r::ComputePipelineDesc cd;
    cd.compute = cs.object.get();
    cd.name = "given-up";
    const r::PipelineHandle pipe = dev->create_compute_pipeline(cd);
    r::BufferDesc bd;
    bd.size = 4096;
    bd.usage = r::BufferUsage::Storage;
    bd.memory = r::MemoryKind::Device;
    bd.name = "given-up";
    const r::BufferHandle data = dev->create_buffer(bd), twin_data = twin->create_buffer(bd);
    const auto record = [&](r::CommandList& list, std::uint32_t loops) {
        const float limit = 1e30f, decay = 0.9999999f;
        std::uint32_t push[8] = {loops, 1, 0, 0, 0, 0, 0, 0};
        std::memcpy(&push[3], &limit, 4);
        std::memcpy(&push[4], &decay, 4);
        list.begin();
        list.push_marker("given-up");
        r::ComputePassDesc cp;
        cp.name = "given-up";
        list.begin_compute_pass(cp);
        list.set_pipeline(pipe);
        list.set_parameter_buffer(r::BindingKind::StorageBuffer, cs.data_slot, data, 0);
        list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
        list.dispatch(1, 1, 1);
        list.end_compute_pass();
        list.pop_marker();
        list.end();
    };
    // timed frames: the stamps of the frame's card time stand on the queue with the dispatch
    dev->set_frame_gpu_span_enabled(true);
    dev->begin_frame();
    dev->end_frame();
    dev->wait_idle();
    twin->wait_idle();
    g_given_up_log.clear();
    jage::core::set_diagnostic_sink(&collect_given_up, nullptr);
    r::CommandList* const list = dev->create_command_list(r::QueueType::Graphics, "given-up");
    r::CommandList* const lists[] = {list};
    record(*list, 4'000'000'000u);
    r::d3d12_faults::fail_next_signal();
    g_gives_up = [&] { dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists)); };
    const jage::core::ProbeRun lost = jage::core::run_probe(jage::core::Probe{"loses", "test", &gives_the_device_up});
    g_gives_up = nullptr;
    const std::string reason = dev->lost_reason();
    std::printf("    lost: %s\n", reason.c_str());
    // what a program still calls until it ends for the loss
    record(*list, 1);
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    dev->destroy(data);
    dev->destroy(pipe);
    dev->destroy_command_list(list);
    const std::uint8_t bytes[256] = {};
    bd.size = sizeof bytes;
    JAGE_CHECK(!dev->create_buffer(bd, bytes).valid());
    for (int frame = 0; frame < 4; ++frame) {
        dev->begin_frame();
        dev->end_frame();
    }
    dev->pipeline_cache_flush();
    twin->destroy(twin_data);
    cs.object.reset();
    const auto end_ms = [](std::unique_ptr<r::Device>& device) {
        const std::int64_t began = p::monotonic_ns();
        device.reset();
        return static_cast<double>(p::monotonic_ns() - began) / 1e6;
    };
    const double dev_ms = end_ms(dev), twin_ms = end_ms(twin);
    // the dispatch still runs, or this program proved nothing
    const std::int64_t cpu = p::process_cpu_ns();
    const jage::test::HangDeadline busy(5.0);
    while (busy.open() && p::process_cpu_ns() - cpu < 100'000'000) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const bool runs = p::process_cpu_ns() - cpu >= 100'000'000;
    const std::unique_ptr<r::Device> next = r::create_device(dd);
    jage::core::ProbeRun after;
    {
        const jage::test::StartRefusalExpected refused;
        after = jage::core::run_probe(jage::core::Probe{"after", "test", &draws_after_the_loss});
    }
    jage::test::install_sink();
    const auto lines = [](std::string_view what) {
        std::size_t n = 0;
        for (std::size_t at = g_given_up_log.find(what); at != std::string::npos; at = g_given_up_log.find(what, at + what.size())) ++n;
        return n;
    };
    JAGE_CHECK(reason.find("no progress") != std::string::npos && reason.find("work is still on a queue") != std::string::npos);
    JAGE_CHECK(lines("not recording") == 0 && lines("no compute pass") == 0 && lines("no pipeline") == 0);
    JAGE_CHECK(lines("stay to the end of the process") == 2);
    (void)jage::test::hang_guard("the end of the device given up", dev_ms, 5000.0, "ms");
    (void)jage::test::hang_guard("the end of its twin", twin_ms, 5000.0, "ms");
    JAGE_CHECK(runs);
    JAGE_CHECK(next == nullptr);
    JAGE_CHECK(lost.not_drawn.empty() && after.ok && after.not_drawn.starts_with("the probe test/loses lost the graphics device with work still on a queue"));
    JAGE_CHECK(lines("the probe test/loses lost the graphics device with work still on a queue, and this process gets no other one there.") == 2);
    std::printf("    %s: the device ended in %.1f ms, its twin in %.1f ms, the dispatch %s; at %lld\n", form.c_str(), dev_ms, twin_ms, runs ? "runs on" : "had ended", static_cast<long long>(p::monotonic_ns()));
}

// Bug: a device given up while its queue worked stood in its own end: WARP waits in a queue's release for the queue's work.
JAGE_TEST(reference, a_d3d12_device_given_up_while_its_queue_works_ends_and_so_does_its_process) {
    if (jage::test::not_under_forced_gles("a D3D12 device given up", "the class refuses D3D12")) return;
    if (jage::test::create_native_device(software_d3d12(false), "a D3D12 device given up while its queue works") == nullptr) return;
    for (const std::string_view form : {"plain", "validation"}) {
        JAGE_CHECK(p::set_env("JAGE_GIVEN_UP_FORM", form));
        p::ProcessResult out;
        const std::string_view args[] = {"given_up_child"};
        const bool ended = jage::test::run_process(p::executable_path(), args, out);
        const std::int64_t now = p::monotonic_ns();
        JAGE_CHECK(p::unset_env("JAGE_GIVEN_UP_FORM"));
        constexpr std::string_view kAt = "; at ";
        const std::size_t at = out.stdout_text.rfind(kAt);
        JAGE_CHECK(ended && at != std::string::npos);
        if (!ended || at == std::string::npos) continue;
        std::printf("%s", out.stdout_text.c_str());
        const std::int64_t last = std::strtoll(out.stdout_text.c_str() + at + kAt.size(), nullptr, 10);
        (void)jage::test::hang_guard("the end of the process after its devices", static_cast<double>(now - last) / 1e6, 5000.0, "ms");
    }
}
#endif

// A D3D12 device removed at a submit: lists made after it record nothing, every call returns, and the device names why once.
JAGE_TEST(reference, a_removed_d3d12_device_names_why_and_every_later_call_returns) {
#if defined(_WIN32)
    r::DeviceDesc dd;
    dd.backend = r::Backend::D3D12;
    dd.prefer_native = false;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "D3D12 device removal test");
    if (dev == nullptr) return;
    JAGE_CHECK(dev->lost_reason().empty());
    // a second device on the same adapter: D3D12 hands both the one ID3D12Device of the process
    std::unique_ptr<r::Device> twin = r::create_device(dd);
    JAGE_CHECK(twin != nullptr && twin->lost_reason().empty());
    g_removal_log.clear();
    jage::core::set_diagnostic_sink(&collect_removal, nullptr);
    r::CommandList* before = dev->create_command_list(r::QueueType::Graphics, "before-removal");
    before->begin();
    before->push_marker("removed-pass");
    before->pop_marker();
    before->end();
    r::d3d12_faults::remove_at_submit(1);
    r::CommandList* const first[] = {before};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, first));
    r::CommandList* after = dev->create_command_list(r::QueueType::Graphics, "after-removal");
    if (after != nullptr) {
        after->begin();
        after->push_marker("after");
        after->draw(3, 1, 0, 0);
        after->pop_marker();
        after->end();
        r::CommandList* const second[] = {after};
        dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, second));
        dev->destroy_command_list(after);
    }
    r::BufferDesc bd;
    bd.size = 256;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "after-removal";
    const r::BufferHandle buffer = dev->create_buffer(bd, {});
    const std::uint8_t bytes[256] = {};
    bd.memory = r::MemoryKind::Device;
    const r::BufferHandle uploaded = dev->create_buffer(bd, bytes);
    const r::QueryPoolHandle pool = dev->create_query_pool(4);
    dev->wait_idle();
    const std::string reason = dev->lost_reason();
    const std::string twin_reason = twin != nullptr ? twin->lost_reason() : std::string();
    dev->destroy_command_list(before);
    jage::test::install_sink();
    std::printf("    lost: %s\n    the twin on the same adapter: %s\n", reason.c_str(), twin_reason.c_str());
    JAGE_CHECK(after != nullptr && !buffer.valid() && !uploaded.valid() && !pool.valid() && dev->gpu_errors() == 1);
    JAGE_CHECK(twin_reason.find("DXGI_ERROR_") != std::string::npos);
    JAGE_CHECK(reason.find("DXGI_ERROR_") != std::string::npos);
    const auto count = [](const std::string& text, std::string_view what) {
        std::size_t n = 0;
        for (std::size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + what.size())) ++n;
        return n;
    };
    JAGE_CHECK(count(g_removal_log, "device removed, found by submit") == 1 && count(g_removal_log, "device removed, found by the device check") == 1);
    JAGE_CHECK(count(g_removal_log, "device removed, found by") == 2);
    for (const std::string_view what : {"allocation failed", "staging failed", "heap failed", "CreateCommandList failed"}) JAGE_CHECK(g_removal_log.find(what) == std::string::npos);
#else
    std::printf("    D3D12 only: skipped\n");
#endif
}

// JAGE_RHI_NO_NATIVE_DEVICE=1 answers as a machine without a graphics driver: the native pick gives the null device, a native
// backend asked for by name is refused naming the switch, and the machine lists no native backend.
JAGE_TEST(reference, the_no_native_device_switch_answers_as_a_machine_without_a_driver) {
    std::string before;
    const bool was_set = p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", before);
    JAGE_CHECK(p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", "1"));
    JAGE_CHECK(!jage::test::graphics_device_declared());
    JAGE_CHECK(!jage::test::has_native_backend());
    JAGE_CHECK(!jage::test::require_native_backend("switch check"));
    JAGE_CHECK(jage::test::create_native_device(r::DeviceDesc{}, "switch check") == nullptr);
    JAGE_CHECK(r::native_devices_hidden());
    const std::vector<r::Backend> here = r::available_backends();
    JAGE_CHECK(std::find(here.begin(), here.end(), r::native_backend()) == here.end() || r::native_backend() == r::Backend::Null);
    const std::unique_ptr<r::Device> picked = r::create_device(r::DeviceDesc{});
    JAGE_CHECK(picked != nullptr && picked->capabilities().backend == r::Backend::Null);
    if (r::native_backend() != r::Backend::Null) {
        jage::core::ThreadErrorScope errors;
        r::DeviceDesc named;
        named.backend = r::native_backend();
        named.prefer_native = false;
        JAGE_CHECK(r::create_device(named) == nullptr && errors.errors() == 1 && errors.first_error().find("JAGE_RHI_NO_NATIVE_DEVICE=1") != std::string_view::npos);
    }
    JAGE_CHECK(was_set ? p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", before) : p::unset_env("JAGE_RHI_NO_NATIVE_DEVICE"));
    JAGE_CHECK(r::native_devices_hidden() == (was_set && before == "1"));
#if defined(__APPLE__) || defined(_WIN32)
    if (!r::native_devices_hidden()) JAGE_CHECK(jage::test::graphics_device_declared());  // macOS and Windows always declare one
#endif
}

// A release build disables fault switches before opening a device: JAGE_RHI_NO_NATIVE_DEVICE=1 must be ignored there while
// remaining active for tests, tools, the editor and development builds.
JAGE_TEST(reference, a_release_build_ignores_the_no_native_device_switch) {
    std::string before;
    const bool was_set = p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", before);
    const bool declared_before = jage::test::graphics_device_declared();
    JAGE_CHECK(p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", "1"));
    JAGE_CHECK(r::native_devices_hidden());

    p::set_fault_switches(false);
    const bool hidden_in_release = r::native_devices_hidden();
    const std::vector<r::Backend> release_backends = r::available_backends();
    const bool has_native = std::find(release_backends.begin(), release_backends.end(), r::native_backend()) != release_backends.end();
    std::unique_ptr<r::Device> release_dev;
    if (declared_before && r::native_backend() != r::Backend::Null) {
        release_dev = r::create_device(r::DeviceDesc{});
    }
    p::set_fault_switches(true);
    JAGE_CHECK(was_set ? p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", before) : p::unset_env("JAGE_RHI_NO_NATIVE_DEVICE"));

    std::printf("    JAGE_RHI_NO_NATIVE_DEVICE=1 in release: hidden=%d has_native=%d backend=%d\n",
                hidden_in_release ? 1 : 0, has_native ? 1 : 0,
                release_dev ? static_cast<int>(release_dev->capabilities().backend) : -1);
    JAGE_CHECK(!hidden_in_release);
    if (declared_before && r::native_backend() != r::Backend::Null) {
        JAGE_CHECK(has_native);
        JAGE_CHECK(release_dev != nullptr && release_dev->capabilities().backend == r::native_backend());
    }
}

namespace {
std::vector<std::string> g_refusals, g_rhi_warnings;
void collect_refusals(const jage::core::Diagnostic& d, void*) {
    if (d.subsystem != "rhi") return;
    if (d.severity == jage::core::Severity::Warning) g_rhi_warnings.emplace_back(d.message);
    if (d.severity < jage::core::Severity::Error) return;
    g_refusals.emplace_back(d.message);
    std::printf("    [rhi] %.*s\n", static_cast<int>(d.message.size()), d.message.data());
}
// The Error line of the refused call, empty when none was emitted.
std::string refusal_of(std::string_view call) {
    for (const std::string& line : g_refusals)
        if (line.find(call) != std::string::npos) return line;
    return {};
}
// Metal's reason ends in " (<domain> <code>)", as "(AGXMetalG17X 3)"; the description may hold parentheses of its own.
bool ends_with_domain_and_code(const std::string& why) {
    const std::size_t open = why.rfind(" (");
    if (open == std::string::npos || !why.ends_with(")")) return false;
    const std::string inner = why.substr(open + 2, why.size() - open - 3);
    const std::size_t space = inner.rfind(' ');
    if (space == std::string::npos || space == 0 || space + 1 == inner.size()) return false;
    return inner.find_first_not_of("-0123456789", space + 1) == std::string::npos;
}
// The backend's reason after "failed: ": D3D12's HRESULT, Vulkan's VkResult, Metal's NSError description, domain and code.
bool names_the_reason(const std::string& line, r::Backend backend) {
    const std::size_t at = line.find("failed: ");
    if (at == std::string::npos) return false;
    const std::string why = line.substr(at + 8);
    switch (backend) {
        case r::Backend::D3D12: return why.find("(0x8") != std::string::npos || why.find("HRESULT 0x8") != std::string::npos;
        case r::Backend::Vulkan: return why.starts_with("VK_ERROR_OUT_OF_DEVICE_MEMORY (-2)");
        case r::Backend::Metal: return !why.starts_with("Metal gave no reason") && ends_with_domain_and_code(why);
        case r::Backend::External: return !why.empty();
        default: return false;
    }
}
}  // namespace

namespace {
// The next graphics pipeline of `backend` is one its driver refuses.
bool refuse_next_pipeline(r::Backend backend) {
#if defined(_WIN32)
    if (backend == r::Backend::D3D12) { r::d3d12_faults::refuse_next_graphics_pipeline(); return true; }
#endif
#if defined(JAGE_RHI_VULKAN)
    if (backend == r::Backend::Vulkan) { r::vulkan_faults::refuse_next_graphics_pipeline(); return true; }
#endif
#if defined(__APPLE__)
    if (backend == r::Backend::Metal) { r::metal_faults::refuse_next_graphics_pipeline(); return true; }
#endif
    if (backend == r::Backend::External) { r::external_faults::refuse_next_graphics_pipeline(); return true; }
    return false;
}

void check_refused_pipeline(r::Device& dev_ref) {
    r::Device* dev = &dev_ref;
    const r::Backend backend = dev->capabilities().backend;
    if (backend == r::Backend::Gles) {
        std::printf("    gles: skipped, a GL program links on a worker at first use, and rhi.gles a_program_that_does_not_link_on_a_worker_fails_with_its_log holds its refusal\n");
        return;
    }
    std::vector<r::ShaderBinding> vb, fb;
    const jage::shaders::Target target = r::shader_target(*dev);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, target, "vsMain", r::ShaderStage::Vertex, vb);
    std::unique_ptr<r::ShaderObject> fs = r::testing::flat_shader(*dev, target, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) return;
    const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.fragment = fs.get();
    pd.attributes = std::span<const r::VertexAttribute>(&attribute, 1);
    pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&layout, 1);
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.name = "refused";
    g_refusals.clear();
    g_rhi_warnings.clear();
    jage::core::set_diagnostic_sink(&collect_refusals, nullptr);
    std::string pipeline_line, root_line;
#if defined(_WIN32)
    if (backend == r::Backend::D3D12) {
        // a warning stored before the call stays a line of its own; the Error holds only the call's messages
        r::d3d12_faults::refuse_next_root_signature(true);
        const r::PipelineHandle refused = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(!refused.valid());
        root_line = refusal_of("CreateRootSignature failed");
        const std::string_view earlier = "jage: a message stored before the root signature's call";
        bool earlier_alone = false;
        for (const std::string& w : g_rhi_warnings) earlier_alone = earlier_alone || w.find(earlier) != std::string::npos;
        std::printf("    the earlier warning %s a line of its own\n", earlier_alone ? "is" : "is not");
        JAGE_CHECK(earlier_alone);
        JAGE_CHECK(root_line.find(earlier) == std::string::npos);
        JAGE_CHECK(root_line.find("CreateRootSignature: ") != std::string::npos);
    }
#endif
    JAGE_CHECK(refuse_next_pipeline(backend));
    const r::PipelineHandle refused = dev->create_graphics_pipeline(pd);
    const r::PipelineHandle made = dev->create_graphics_pipeline(pd);
    (void)r::external_faults::take_refuse_next_graphics_pipeline();
    jage::test::install_sink();
    JAGE_CHECK(!refused.valid());
    JAGE_CHECK(made.valid());
    pipeline_line = refusal_of(backend == r::Backend::D3D12 ? "CreateGraphicsPipelineState failed"
                               : backend == r::Backend::Vulkan ? "vkCreateGraphicsPipelines failed"
                               : backend == r::Backend::External ? "create_graphics_pipeline refused"
                               : "newRenderPipelineState failed");
    std::printf("    %s: the refused pipeline's Error: %s\n", std::string(r::backend_name(backend)).c_str(), pipeline_line.empty() ? "none" : pipeline_line.c_str());
    JAGE_CHECK(pipeline_line.find("create_graphics_pipeline refused") != std::string::npos);
    JAGE_CHECK(names_the_reason(pipeline_line, backend));
    if (backend == r::Backend::D3D12) {
        std::printf("    the refused root signature's Error: %s\n", root_line.empty() ? "none" : root_line.c_str());
        JAGE_CHECK(names_the_reason(root_line, backend));
    }
    if (made.valid()) dev->destroy(made);
    dev->wait_idle();
}
}  // namespace

// A refused pipeline (D3D12: also a root signature) names the backend's reason; Vulkan leaves an invalid description undefined, so its refusal is forced.
JAGE_TEST(reference, a_pipeline_the_backend_refuses_names_the_backends_reason) {
    r::DeviceDesc dd = suite_desc();
    dd.validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "a backend that refuses a pipeline");
    if (dev == nullptr) return;
    check_refused_pipeline(*dev);
}

namespace {
// One graphics pipeline green over the left half, one that writes red alone over the right half, each with the driver's misses its create cost.
struct TwoHalves {
    bool ran = false, refused = false, software = false;
    std::string backend;  // the made device's own: the suite's desc may leave the choice open
    std::uint8_t left[4] = {}, right[4] = {};
    std::uint32_t first_misses = 0, second_misses = 0;
    std::vector<std::uint8_t> list;
    std::set<std::uint64_t> made;
};
enum class Listing : std::uint8_t { None, Listed, Made, Unmade, Remade };
TwoHalves draw_two_halves(const std::string& cache, const std::string& proven, bool refuse, Listing listing = Listing::None) {
    TwoHalves out;
    r::DeviceDesc dd = suite_desc();
    dd.validation = true;
    dd.pipeline_cache_directory = cache;
    dd.proven_pipelines = proven;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr) return out;
    out.backend = std::string(r::backend_name(dev->capabilities().backend));
    out.software = dev->capabilities().software;
    std::vector<r::ShaderBinding> vb, fb;
    r::record_pipelines(true);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, r::shader_target(*dev), "vsMain", r::ShaderStage::Vertex, vb);
    std::unique_ptr<r::ShaderObject> fs = r::testing::flat_shader(*dev, r::shader_target(*dev), "fsMain", r::ShaderStage::Fragment, fb);
    if (vs == nullptr || fs == nullptr) { r::record_pipelines(false); return out; }
    struct V { float x, y, z; };
    const V verts[] = {{-1, -1, 0.5f}, {0, -1, 0.5f}, {0, 1, 0.5f}, {-1, -1, 0.5f}, {0, 1, 0.5f}, {-1, 1, 0.5f},
                       {0, -1, 0.5f}, {1, -1, 0.5f}, {1, 1, 0.5f}, {0, -1, 0.5f}, {1, 1, 0.5f}, {0, 1, 0.5f}};
    r::BufferDesc vbd;
    vbd.size = sizeof verts;
    vbd.usage = r::BufferUsage::Vertex;
    vbd.memory = r::MemoryKind::Device;
    vbd.name = "halves-vb";
    const r::BufferHandle vbuf = dev->create_buffer(vbd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(verts), sizeof verts));
    r::TextureDesc ctd;
    ctd.width = ctd.height = 8;
    ctd.format = r::Format::RGBA8Unorm;
    ctd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    ctd.name = "halves";
    const r::TextureHandle color = dev->create_texture(ctd);
    const std::uint32_t pitch = r::texture_copy_pitch(8 * 4);
    r::BufferDesc rbd;
    rbd.size = static_cast<std::uint64_t>(pitch) * 8;
    rbd.memory = r::MemoryKind::Readback;
    rbd.usage = r::BufferUsage::CopyDest;
    rbd.name = "halves-readback";
    const r::BufferHandle readback = dev->create_buffer(rbd);
    const r::VertexAttribute attr{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.fragment = fs.get();
    pd.attributes = std::span<const r::VertexAttribute>(&attr, 1);
    pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&layout, 1);
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.raster.cull = r::CullMode::None;
    pd.name = "left-half";
    pd.listed_only = listing != Listing::None;
    pd.given_back = listing >= Listing::Unmade;
    const auto create = [&](std::uint32_t& misses) {
        const std::uint32_t before = dev->frame_stats().pipeline_misses;
        const r::PipelineHandle h = dev->create_graphics_pipeline(pd);
        misses = dev->frame_stats().pipeline_misses - before;
        return h;
    };
    const r::PipelineHandle first = create(out.first_misses);
    pd.blend[0].write_mask = 1;
    pd.name = "right-half";
    if (refuse) {
        jage::core::set_diagnostic_sink(&collect_refusals, nullptr);
        JAGE_CHECK(refuse_next_pipeline(dev->capabilities().backend));
        const r::PipelineHandle broken = dev->create_graphics_pipeline(pd);
        out.refused = !broken.valid() || !dev->make_listed(broken, pd);
        if (broken.valid()) dev->destroy(broken);
        jage::test::install_sink();
    }
    const r::PipelineHandle second = create(out.second_misses);
    if (listing >= Listing::Made) {
        r::GraphicsPipelineDesc left = pd;
        left.blend[0].write_mask = r::BlendState{}.write_mask;
        left.name = "left-half";
        JAGE_CHECK(dev->make_listed(first, left) && dev->make_listed(second, pd) && dev->make_listed(second, pd));
        for (int i = 0; listing >= Listing::Unmade && i < 2; ++i) for (const r::PipelineHandle h : {first, second}) dev->unmake_listed(h);
        if (listing == Listing::Remade) JAGE_CHECK(dev->make_listed(first, left) && dev->make_listed(second, pd));
    }
    r::record_pipelines(false);
    out.list = r::recorded_pipelines();
    out.made = r::made_graphics_pipelines();
    JAGE_CHECK(first.valid() && second.valid());
    if (!first.valid() || !second.valid()) return out;
    struct Push { float color[4]; float offset[4]; };
    const auto push_bytes = [](const Push& v) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&v), sizeof v); };
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics);
    dev->begin_frame();
    cl->begin();
    const r::TextureBarrier pre[] = {{color, r::ResourceState::Common, r::ResourceState::RenderTarget}};
    cl->barrier(pre, {});
    r::RenderPassDesc rp;
    rp.name = "halves-pass";
    rp.color_count = 1;
    rp.colors[0].texture = color;
    rp.colors[0].load = r::LoadOp::Clear;
    rp.colors[0].store = r::StoreOp::Store;
    cl->begin_render_pass(rp);
    cl->set_viewport(r::Viewport{0, 0, 8, 8, 0, 1});
    cl->set_scissor(r::Rect{0, 0, 8, 8});
    cl->set_vertex_buffer(0, vbuf, 0);
    const Push green{{0, 1, 0, 1}, {0, 0, 0, 0}}, white{{1, 1, 1, 1}, {0, 0, 0, 0}};
    cl->set_pipeline(first);
    cl->push_constants(push_bytes(green));
    cl->draw(6, 1, 0, 0);
    cl->set_pipeline(second);
    cl->push_constants(push_bytes(white));
    cl->draw(6, 1, 6, 0);
    cl->end_render_pass();
    const r::TextureBarrier post[] = {{color, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
    cl->barrier(post, {});
    cl->copy_texture_to_buffer(color, r::TextureRegion{}, readback, 0, pitch);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    if (const auto* mapped = static_cast<const std::uint8_t*>(dev->map(readback)); mapped != nullptr) {
        std::memcpy(out.left, mapped + static_cast<std::size_t>(4) * pitch + 2 * 4, 4);
        std::memcpy(out.right, mapped + static_cast<std::size_t>(4) * pitch + 6 * 4, 4);
        out.ran = true;
    }
    dev->unmap(readback);
    dev->end_frame();
    dev->wait_idle();
    dev->destroy_command_list(cl);
    for (const r::PipelineHandle h : {first, second}) dev->destroy(h);
    dev->destroy(readback);
    dev->destroy(color);
    dev->destroy(vbuf);
    JAGE_CHECK(refuse || vulkan_validation_messages(*dev) == 0);
    return out;
}
}  // namespace

// A pipeline an earlier run's driver took is recorded without the driver and draws nothing; another state of it is made, and one the driver refuses still fails.
JAGE_TEST(reference, a_proven_pipeline_is_listed_and_never_made_while_a_changed_one_is) {
    if (!jage::test::require_native_backend("the driver's pipelines left out of a run", suite_desc().backend)) return;
    if (suite_desc().backend == r::Backend::Gles) { std::printf("    gles: skipped, that device makes every pipeline\n"); return; }
    const jage::test::TempDir tmp("proven-pipelines");
    const std::string proven = p::join(tmp.path(), "pipelines.made");
    const TwoHalves all = draw_two_halves(p::join(tmp.path(), "a"), {}, false);
    // under Metal's shader validation the device keeps no archive and counts no miss: there the picture alone tells what was made
    std::string env;
    const std::uint32_t miss = all.backend == "metal" && p::get_env("MTL_SHADER_VALIDATION", env) && env == "1" ? 0 : 1;
    JAGE_CHECK(all.ran && all.made.size() == 2 && all.first_misses == miss && all.second_misses == miss);
    JAGE_CHECK(all.left[0] < 20 && all.left[1] > 230 && all.right[0] > 230 && all.right[1] < 20);
    // the first of the two alone is proven: the other is the changed project's
    TwoHalves one;
    for (const std::uint64_t hash : all.made) {
        JAGE_CHECK(jage::shaders::write_made_pipelines(proven, {all.backend, {hash}}));
        one = draw_two_halves(p::join(tmp.path(), std::to_string(hash)), proven, false);
        if (one.ran && one.left[1] < 20) break;
    }
    std::printf("    proven: %u and %u misses, left (%u,%u,%u) right (%u,%u,%u), %zu bytes of list against %zu\n", one.first_misses, one.second_misses, one.left[0], one.left[1], one.left[2], one.right[0], one.right[1],
                one.right[2], one.list.size(), all.list.size());
    JAGE_CHECK(one.ran && one.first_misses == 0 && one.second_misses == miss);
    JAGE_CHECK(one.left[0] < 20 && one.left[1] < 20 && one.right[0] > 230 && one.right[1] < 20);
    JAGE_CHECK(one.list == all.list && one.made == all.made);
    const TwoHalves broken = draw_two_halves(p::join(tmp.path(), "refused"), proven, true);
    JAGE_CHECK(broken.refused && broken.first_misses == 0);
    // both proven: the driver makes neither
    JAGE_CHECK(jage::shaders::write_made_pipelines(proven, {all.backend, all.made}));
    const TwoHalves none = draw_two_halves(p::join(tmp.path(), "none"), proven, false);
    JAGE_CHECK(none.ran && none.first_misses == 0 && none.second_misses == 0 && none.left[1] < 20 && none.right[0] < 20 && none.list == all.list);
}

// A census's pipeline enters the list as a made one does, costs the driver nothing until make_listed and draws from then on; what the driver refuses is told there.
JAGE_TEST(reference, a_listed_pipeline_has_the_list_of_a_made_one_and_draws_once_it_is_made) {
    if (!jage::test::require_native_backend("pipelines listed before the driver makes them", suite_desc().backend)) return;
    if (suite_desc().backend == r::Backend::Gles) { std::printf("    gles: skipped, that device makes every pipeline\n"); return; }
    const jage::test::TempDir tmp("listed-pipelines");
    const TwoHalves all = draw_two_halves(p::join(tmp.path(), "a"), {}, false);
    const TwoHalves listed = draw_two_halves(p::join(tmp.path(), "b"), {}, false, Listing::Listed);
    JAGE_CHECK(all.ran && listed.ran && listed.first_misses == 0 && listed.second_misses == 0 && listed.list == all.list && listed.made.empty());
    JAGE_CHECK(listed.left[1] < 20 && listed.right[0] < 20);
    const TwoHalves made = draw_two_halves(p::join(tmp.path(), "c"), {}, false, Listing::Made);
    JAGE_CHECK(made.ran && made.list == all.list && made.made == all.made && made.left[1] > 230 && made.right[0] > 230 && made.right[1] < 20);
    JAGE_CHECK(draw_two_halves(p::join(tmp.path(), "refused"), {}, true, Listing::Listed).refused);
}

// What a census gives back is a listed pipeline again: both lists keep it, it draws nothing, and the driver can make it a second time.
JAGE_TEST(reference, a_pipeline_given_back_is_only_listed_again_and_stays_in_both_lists) {
    if (!jage::test::require_native_backend("the driver's object of a listed pipeline given back", suite_desc().backend)) return;
    if (suite_desc().backend == r::Backend::Gles) { std::printf("    gles: skipped, that device makes every pipeline\n"); return; }
    const jage::test::TempDir tmp("given-back");
    const TwoHalves made = draw_two_halves(p::join(tmp.path(), "a"), {}, false, Listing::Made);
    const TwoHalves back = draw_two_halves(p::join(tmp.path(), "b"), {}, false, Listing::Unmade);
    JAGE_CHECK(made.ran && back.ran && back.list == made.list && back.made == made.made && back.left[1] < 20 && back.right[0] < 20);
    // the pipeline library of a software D3D12 device would keep both alive
    std::vector<p::FileInfo> cached;
    if (back.backend == "d3d12" && back.software) JAGE_CHECK(!p::list_directory(p::join(tmp.path(), "b"), cached) || std::ranges::none_of(cached, [](const p::FileInfo& f) { return f.name.ends_with(".bin"); }));
    const TwoHalves again = draw_two_halves(p::join(tmp.path(), "c"), {}, false, Listing::Remade);
    JAGE_CHECK(again.ran && again.list == made.list && again.left[1] > 230 && again.right[0] > 230 && again.right[1] < 20);
}

#if defined(__APPLE__)
// A census keeps a Metal stage's text until a pipeline needs it: a text Metal refuses fails the pipeline that asks for it, with the shader's name.
JAGE_TEST(reference, a_text_compiled_on_first_use_fails_the_pipeline_that_needs_it_by_name) {
    if (!jage::test::require_native_backend("Metal text compiled at a pipeline", suite_desc().backend)) return;
    r::DeviceDesc dd = suite_desc();
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend != r::Backend::Metal) { std::printf("    skipped, no Metal device\n"); return; }
    std::vector<r::ShaderBinding> vb;
    const std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, r::shader_target(*dev), "vsMain", r::ShaderStage::Vertex, vb);
    const std::string_view text = "fragment float4 fsBroken() { return no_such_name; }";
    r::ShaderDesc sd;
    sd.stage = r::ShaderStage::Fragment;
    sd.code = {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
    sd.entry = "fsBroken";
    sd.code_hash = 4516;
    sd.name = "broken.slang";
    sd.on_first_use = true;
    const std::unique_ptr<r::ShaderObject> fs = dev->create_shader(sd);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) return;
    const r::VertexAttribute attr{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.fragment = fs.get();
    pd.attributes = std::span<const r::VertexAttribute>(&attr, 1);
    pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&layout, 1);
    pd.name = "broken-text";
    pd.listed_only = true;
    const r::PipelineHandle h = dev->create_graphics_pipeline(pd);
    jage::core::set_diagnostic_sink(&collect_refusals, nullptr);
    const bool made = h.valid() && dev->make_listed(h, pd);
    const std::string line = refusal_of("Metal compile of the shader broken.slang fsBroken");
    jage::test::install_sink();
    std::printf("    %s\n", line.empty() ? "no Error" : line.substr(0, line.find('\n')).c_str());
    JAGE_CHECK(h.valid() && !made && !line.empty());
    if (h.valid()) dev->destroy(h);
}
#endif

// An external backend consuming external_faults::take_refuse_next_graphics_pipeline refuses one pipeline naming its reason and builds the next.
JAGE_TEST(reference, an_external_backend_refusing_a_pipeline_through_the_fault_hook_names_its_reason) {
    struct RefusableExternalDevice final : r::testing::ForwardingDevice {
        using ForwardingDevice::ForwardingDevice;
        r::PipelineHandle create_graphics_pipeline(const r::GraphicsPipelineDesc& desc) override {
            if (r::external_faults::take_refuse_next_graphics_pipeline()) {
                r::note_pipeline_failure();
                const std::string tag = desc.name.empty() ? std::string("create_graphics_pipeline") : "create_graphics_pipeline " + std::string(desc.name);
                jage::core::emit(jage::core::Severity::Error, "rhi", tag + ": externalCreateGraphicsPipeline failed: forced refusal (-1)");
                return {};
            }
            return ForwardingDevice::create_graphics_pipeline(desc);
        }
    };
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    std::unique_ptr<r::Device> inner = r::create_device(dd);
    JAGE_CHECK(inner != nullptr);
    if (inner == nullptr) return;
    RefusableExternalDevice ext(std::move(inner), "refusable-external");
    check_refused_pipeline(ext);
}

#if defined(_WIN32)
namespace {
r::Backend g_probe_backend = r::Backend::Null;
bool validates_without_a_layer() {
    r::DeviceDesc dd;
    dd.validation = true;
    r::d3d12_faults::hide_next_debug_queue();
    const std::unique_ptr<r::Device> dev = r::create_device(dd);
    g_probe_backend = dev != nullptr ? dev->capabilities().backend : r::Backend::Null;
    return dev != nullptr;
}
}  // namespace

JAGE_TEST(reference, a_required_d3d12_debug_layer_cannot_silently_disappear) {
    if (jage::test::not_under_forced_gles("D3D12 layer", "the class refuses D3D12")) return;
    if (!jage::test::require_native_backend("D3D12 layer", r::Backend::D3D12)) return;
    constexpr std::string_view flag = "JAGE_REQUIRE_D3D12_LAYER";
    std::string previous;
    const bool had = p::get_env(flag, previous);
    r::DeviceDesc dd;
    dd.backend = r::Backend::D3D12;
    dd.prefer_native = false;
    dd.validation = true;
    if (had && !previous.empty() && previous != "0") {
        const auto count = r::validation_count_in_process().devices;
        const auto real = r::create_device(dd);
        JAGE_CHECK(real && r::validation_count_in_process().devices > count);
    }
    JAGE_CHECK(p::set_env(flag, "1"));
    {
        jage::core::ThreadErrorScope errors;
        r::d3d12_faults::hide_next_debug_queue();
        const auto missing = r::create_device(dd);
        JAGE_CHECK(!missing && errors.errors() != 0 && errors.first_error().find(flag) != std::string_view::npos);
    }
    {
        const jage::test::StartRefusalExpected refused;
        const jage::core::ProbeRun run = jage::core::run_probe(jage::core::Probe{"required", "test", &validates_without_a_layer});
        JAGE_CHECK(g_probe_backend == r::Backend::Null && run.not_drawn.find("install Graphics Tools (Settings, Optional features) or run without JAGE_REQUIRE_D3D12_LAYER") != std::string::npos);
    }
    // a person's machine: no layer and no variable, and the probe draws without validation
    JAGE_CHECK(p::unset_env(flag));
    {
        const jage::core::ProbeRun run = jage::core::run_probe(jage::core::Probe{"plain", "test", &validates_without_a_layer});
        JAGE_CHECK(run.ok && run.not_drawn.empty() && g_probe_backend == r::Backend::D3D12);
    }
    JAGE_CHECK(p::set_env(flag, "0"));
    r::d3d12_faults::hide_next_debug_queue();
    const auto optional = r::create_device(dd);
    JAGE_CHECK(optional != nullptr);
    JAGE_CHECK(had ? p::set_env(flag, previous) : p::unset_env(flag));
}
#endif

// The harness counts a D3D12 debug layer message as it counts a Vulkan one: a barrier from a state the texture is not in reaches its count.
JAGE_TEST(reference, a_layer_message_on_a_validating_device_reaches_the_harness_count) {
    r::DeviceDesc dd = suite_desc();
    dd.validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "a validating device");
    if (dev == nullptr) return;
    if (r::validation_count_in_process().devices == 0) { std::printf("    no counting validation layer: not checked\n"); return; }
    const jage::test::ValidationMessagesExpected expected;
    r::TextureDesc td;
    td.width = td.height = 4;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource;
    td.name = "wrong-before-state";
    const r::TextureHandle tex = dev->create_texture(td);
    const std::uint64_t seen = jage::test::validation_messages_seen();
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "wrong-before-state");
    cl->begin();
    const r::TextureBarrier to_read[] = {{tex, r::ResourceState::Common, r::ResourceState::ShaderRead}};
    cl->barrier(to_read, {});
    const r::TextureBarrier wrong[] = {{tex, r::ResourceState::Common, r::ResourceState::CopySource}};  // the texture is in ShaderRead
    cl->barrier(wrong, {});
    cl->end();
    r::CommandList* lists[] = {cl};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    dev->destroy_command_list(cl);
    dev->destroy(tex);
    dev->wait_idle();
    const std::uint64_t counted = jage::test::validation_messages_seen() - seen;
    std::printf("    %s: %llu layer messages reached the harness's count\n", std::string(r::backend_name(dev->capabilities().backend)).c_str(), static_cast<unsigned long long>(counted));
    JAGE_CHECK(dev->capabilities().backend != r::Backend::D3D12 || counted >= 1);
}

// A colour factor in an alpha blend slot means its alpha: each of the four builds a pipeline under validation without a message.
JAGE_TEST(reference, colour_factors_in_the_alpha_blend_slots_build_without_a_layer_message) {
    r::DeviceDesc dd = suite_desc();
    dd.validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "colour factors in alpha slots");
    if (dev == nullptr) return;
    std::vector<r::ShaderBinding> vb, fb;
    const jage::shaders::Target target = r::shader_target(*dev);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, target, "vsMain", r::ShaderStage::Vertex, vb);
    std::unique_ptr<r::ShaderObject> fs = r::testing::flat_shader(*dev, target, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) return;
    const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    const jage::test::QuietDevices quiet;
    int built = 0;
    for (const r::BlendFactor f : {r::BlendFactor::SrcColor, r::BlendFactor::OneMinusSrcColor, r::BlendFactor::DstColor, r::BlendFactor::OneMinusDstColor}) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.attributes = std::span<const r::VertexAttribute>(&attribute, 1);
        pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&layout, 1);
        pd.color_formats[0] = r::Format::RGBA8Unorm;
        pd.blend[0].enabled = true;
        pd.blend[0].src_color = f; pd.blend[0].dst_color = r::BlendFactor::Zero;
        pd.blend[0].src_alpha = f; pd.blend[0].dst_alpha = f;
        pd.name = "alpha-slot-colour-factor";
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        if (p.valid()) { ++built; dev->destroy(p); }
    }
    std::printf("    %d of 4 pipelines built on %s\n", built, std::string(r::backend_name(dev->capabilities().backend)).c_str());
    JAGE_CHECK(built == 4);
    dev->wait_idle();
}

// Metal gpuarchiver cleanup: owned bundles (JAGE tool/test id or JageBuildId) remove gpuarchiver-* on flush; foreign/unbundled skip.
JAGE_TEST(gpuarchiver, owned_bundle_removes_gpuarchiver_folders_on_flush_and_foreign_bundle_is_untouched) {
#if defined(__APPLE__)
    JAGE_CHECK(!r::metal_cache::is_jage_owned_bundle("", false));
    JAGE_CHECK(!r::metal_cache::is_jage_owned_bundle("", true));
    JAGE_CHECK(!r::metal_cache::is_jage_owned_bundle("org.python.python", false));
    JAGE_CHECK(!r::metal_cache::is_jage_owned_bundle("io.jage.engine.other", false));
    JAGE_CHECK(r::metal_cache::is_jage_owned_bundle("io.jage.engine", false));
    JAGE_CHECK(r::metal_cache::is_jage_owned_bundle("de.silentfuture.jage-test.rhi-gpuarchiver", false));
    JAGE_CHECK(r::metal_cache::is_jage_owned_bundle("com.example.game", true));

    auto count_gpuarchiver = [](const std::string& bundle_cache) -> std::size_t {
        std::vector<p::FileInfo> entries;
        if (!p::list_directory(p::join(bundle_cache, "com.apple.gpuarchiver"), entries)) return 0;
        std::size_t count = 0;
        for (const p::FileInfo& e : entries) if (e.directory && e.name.starts_with("gpuarchiver-")) ++count;
        return count;
    };

    std::string child_mode;
    if (p::get_env("JAGE_RHI_GPUARCHIVER_CHILD", child_mode) && !child_mode.empty()) {
        std::string pipe_dir, ready_file, contend_lock, cache_check, expect_str;
        JAGE_CHECK(p::get_env("JAGE_RHI_GPUARCHIVER_PIPE_DIR", pipe_dir) && !pipe_dir.empty());
        r::DeviceDesc dd = suite_desc();
        dd.pipeline_cache_directory = pipe_dir;
        std::optional<p::ConfinementScope> call;
        if (child_mode == "confined") call.emplace(p::Confinement{{p::resolved_path(pipe_dir)}, {p::resolved_path(jage::shaders::engine_library_path())}});
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return;
        std::vector<std::uint8_t> out;
        std::string error;
        bool rendered = false;
        for (const r::ReferenceCase& c : r::reference_cases()) {
            if (std::string_view(c.name) == "triangle") { rendered = r::render_reference(*dev, c, out, error); break; }
        }
        JAGE_CHECK(rendered && dev->frame_stats().pipeline_misses >= 1);
        std::string formats;
        if (p::get_env("JAGE_RHI_GPUARCHIVER_FORMATS", formats) && !formats.empty()) {
            static constexpr std::string_view source =
                "#include <metal_stdlib>\nusing namespace metal;\nstruct V { float4 p [[position]]; float2 uv; };\n"
                "vertex V vsFull(uint id [[vertex_id]]) { V v; v.uv = float2((id << 1) & 2, id & 2); v.p = float4(v.uv * 2 - 1, 0, 1); return v; }\n"
                "fragment float4 fsUv(V in [[stage_in]]) { return float4(in.uv, 0.25, 1); }\n";
            std::unique_ptr<r::ShaderObject> stages[2];
            for (std::size_t i = 0; i < 2; ++i) {
                r::ShaderDesc sd;
                sd.stage = i == 0 ? r::ShaderStage::Vertex : r::ShaderStage::Fragment;
                sd.code = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(source.data()), source.size());
                sd.entry = i == 0 ? "vsFull" : "fsUv";
                sd.code_hash = 0x6a72'0000'0000'0001ull + i;
                sd.name = "gpuarchiver-formats";
                stages[i] = dev->create_shader(sd);
                JAGE_CHECK(stages[i] != nullptr);
                if (stages[i] == nullptr) return;
            }
            std::string own_cache;
            const bool counted = p::get_env("JAGE_RHI_GPUARCHIVER_CHECK_CACHE", own_cache) && !own_cache.empty();
            const std::size_t before_adds = counted ? count_gpuarchiver(own_cache) : 0;
            bool pipelines_made = true;
            for (const r::Format format : {r::Format::RGBA8Unorm, r::Format::BGRA8Unorm, r::Format::BGRA8Srgb}) {
                r::GraphicsPipelineDesc pd;
                pd.vertex = stages[0].get();
                pd.fragment = stages[1].get();
                pd.raster.cull = r::CullMode::None;
                pd.color_formats[0] = format;
                pd.name = "gpuarchiver-formats";
                const r::PipelineHandle h = dev->create_graphics_pipeline(pd);
                JAGE_CHECK(h.valid());
                pipelines_made = pipelines_made && h.valid();
                if (h.valid()) dev->destroy(h);
            }
            std::printf("    child gpuarchiver-* folders made while pipelines were added, before the flush: %zu\n", (counted ? count_gpuarchiver(own_cache) : 0) - before_adds);
            if (formats == "exit-now") {
                const bool child_ok = !pipe_dir.empty() && rendered && dev->frame_stats().pipeline_misses >= 1 && pipelines_made && counted;
                if (!child_ok) std::printf("    FAIL child before exit_now: rendered=%d pipelines=%d cache=%d\n", rendered ? 1 : 0, pipelines_made ? 1 : 0, counted ? 1 : 0);
                std::printf("    child left with exit_now, no flush, no teardown, taken=%zu\n", r::metal_cache::made_folders(p::join(own_cache, "com.apple.gpuarchiver")).size());
                std::fflush(stdout);
                p::exit_now(child_ok ? 0 : 1);
            }
            if (formats == "killed") {
                std::printf("    child ended as a killed process does, %zu folder(s) taken\n", r::metal_cache::made_folders(p::join(own_cache, "com.apple.gpuarchiver")).size());
                std::fflush(stdout);
                ::_exit(rendered ? 0 : 1);
            }
        }
        const bool has_contend = p::get_env("JAGE_RHI_GPUARCHIVER_CONTEND_LOCK", contend_lock) && !contend_lock.empty();
        std::string rendered_file, contend_go;
        if (p::get_env("JAGE_RHI_GPUARCHIVER_RENDERED_FILE", rendered_file) && !rendered_file.empty() &&
            p::get_env("JAGE_RHI_GPUARCHIVER_CONTEND_GO", contend_go) && !contend_go.empty()) {
            JAGE_CHECK(p::write_text(rendered_file, "rendered"));
            const auto go_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (!p::exists(contend_go) && std::chrono::steady_clock::now() < go_deadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            JAGE_CHECK(p::exists(contend_go));
        }
        bool probe_blocked = false;
        if (has_contend) {
            const int lfd = ::open(contend_lock.c_str(), O_RDONLY | O_CLOEXEC);
            JAGE_CHECK(lfd >= 0);
            if (lfd >= 0) {
                const int rc = ::flock(lfd, LOCK_EX | LOCK_NB);
                const int err = errno;
                ::close(lfd);
                probe_blocked = (rc != 0 && err == EWOULDBLOCK);
                JAGE_CHECK(probe_blocked);
            }
        }
        const auto t_before = std::chrono::steady_clock::now();
        if (p::get_env("JAGE_RHI_GPUARCHIVER_READY_FILE", ready_file) && !ready_file.empty()) {
            JAGE_CHECK(p::write_text(ready_file, "ready"));
        }
        dev->pipeline_cache_flush();
        const auto wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_before).count();
        if (has_contend) {
            std::printf("    contending child probe_ewouldblock=%d flush_ms=%lld\n", probe_blocked ? 1 : 0, static_cast<long long>(wait_ms));
        }
        // Count while dev is still alive (before dev.reset()) to test the per-flush deletion directly.
        if (p::get_env("JAGE_RHI_GPUARCHIVER_CHECK_CACHE", cache_check) && !cache_check.empty() &&
            p::get_env("JAGE_RHI_GPUARCHIVER_EXPECT_COUNT", expect_str) && !expect_str.empty()) {
            const std::size_t expected = static_cast<std::size_t>(std::strtoull(expect_str.c_str(), nullptr, 10));
            const std::size_t before_reset = count_gpuarchiver(cache_check);
            std::printf("    child after-flush before-reset gpuarchiver-* count: %zu (expected %zu)\n", before_reset, expected);
            JAGE_CHECK(before_reset == expected);
        }
        std::string live_lock_check, hold_ready, hold_go;
        const bool check_live = p::get_env("JAGE_RHI_GPUARCHIVER_LIVE_LOCK", live_lock_check) && !live_lock_check.empty();
        if (check_live) {
            const int lfd = ::open(live_lock_check.c_str(), O_RDONLY | O_CLOEXEC);
            JAGE_CHECK(lfd >= 0);
            if (lfd >= 0) {
                const int rc = ::flock(lfd, LOCK_EX | LOCK_NB);
                const int err = errno;
                ::close(lfd);
                std::printf("    child live-lock while-alive ewouldblock=%d\n", (rc != 0 && err == EWOULDBLOCK) ? 1 : 0);
                JAGE_CHECK(rc != 0 && err == EWOULDBLOCK);
            }
        }
        if (p::get_env("JAGE_RHI_GPUARCHIVER_HOLD_READY", hold_ready) && !hold_ready.empty() &&
            p::get_env("JAGE_RHI_GPUARCHIVER_HOLD_GO", hold_go) && !hold_go.empty()) {
            JAGE_CHECK(p::write_text(hold_ready, "held"));
            const auto hold_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (!p::exists(hold_go) && std::chrono::steady_clock::now() < hold_deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            JAGE_CHECK(p::exists(hold_go));
        }
        dev.reset();
        if (check_live) {
            const int lfd = ::open(live_lock_check.c_str(), O_RDONLY | O_CLOEXEC);
            JAGE_CHECK(lfd >= 0);
            if (lfd >= 0) {
                const int rc = ::flock(lfd, LOCK_EX | LOCK_NB);
                const int err = errno;
                ::close(lfd);
                std::printf("    child live-lock after-reset still-held=%d\n", (rc != 0 && err == EWOULDBLOCK) ? 1 : 0);
                JAGE_CHECK(rc != 0 && err == EWOULDBLOCK);
            }
        }
        return;
    }

    if (!jage::test::require_native_backend("Metal gpuarchiver cleanup", suite_desc().backend)) return;
    char cache_buf[4096] = {};
    const std::size_t n = ::confstr(_CS_DARWIN_USER_CACHE_DIR, cache_buf, sizeof(cache_buf));
    JAGE_CHECK(n > 0 && n <= sizeof(cache_buf));
    if (n == 0 || n > sizeof(cache_buf)) return;
    const std::string darwin_cache(cache_buf);

    const std::string pid_str = std::to_string(p::current_process_id());
    const std::string owned_id = "de.silentfuture.jage-test.rhi-gpuarchiver-" + pid_str;
    const std::string foreign_id = "com.example.jage-foreign-gpuarchiver-" + pid_str;
    const std::string owned_cache = p::join(darwin_cache, owned_id);
    const std::string foreign_cache = p::join(darwin_cache, foreign_id);
    const jage::test::TempDir work_tmp("rhi-gpuarchiver", false);
    const std::string& work = work_tmp.path();
    (void)p::remove_directory(owned_cache);
    (void)p::remove_directory(foreign_cache);

    struct Cleanup {
        std::string b, c;
        ~Cleanup() {
            (void)p::remove_directory(b);
            (void)p::remove_directory(c);
        }
    } cleanup{owned_cache, foreign_cache};

    const std::string self_exe = p::join(p::executable_directory(), "jage_rhi_tests");
    std::vector<std::uint8_t> exe_bytes;
    JAGE_CHECK(p::read_file(self_exe, exe_bytes));
    if (exe_bytes.empty()) return;

    auto make_bundle = [&](std::string_view name, std::string_view bundle_id, bool with_build_id) -> std::string {
        const std::string contents = p::join(p::join(work, std::string(name) + ".app"), "Contents");
        const std::string macos_dir = p::join(contents, "MacOS");
        const std::string exe_dst = p::join(macos_dir, "jage_rhi_tests");
        if (!p::create_directories(macos_dir) || !p::write_file(exe_dst, exe_bytes)) return {};
        if (::chmod(exe_dst.c_str(), 0755) != 0) return {};
        std::string plist =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\"><dict>\n"
            "  <key>CFBundleExecutable</key><string>jage_rhi_tests</string>\n"
            "  <key>CFBundleIdentifier</key><string>" + std::string(bundle_id) + "</string>\n";
        if (with_build_id) plist += "  <key>JageBuildId</key><string>rhi-gpuarchiver-test</string>\n";
        plist += "</dict></plist>\n";
        if (!p::write_text(p::join(contents, "Info.plist"), plist)) return {};
        return exe_dst;
    };

    // Owned bundle (with JageBuildId): deletes only its own flush folder before dev.reset() and preserves pre-existing folders.
    const std::string owned_exe = make_bundle("Owned", owned_id, true);
    JAGE_CHECK(!owned_exe.empty());
    const std::string pre_existing = p::join(p::join(owned_cache, "com.apple.gpuarchiver"), "gpuarchiver-preexisting");
    JAGE_CHECK(p::create_directories(pre_existing));
    const std::string owned_pipe = p::join(work, "pipe-owned");
    const std::string_view child_args[] = {"gpuarchiver"};
    {
        const std::pair<std::string, std::string> owned_env[] = {
            {"JAGE_RHI_GPUARCHIVER_CHILD", "1"},
            {"JAGE_RHI_GPUARCHIVER_PIPE_DIR", owned_pipe},
            {"JAGE_RHI_GPUARCHIVER_READY_FILE", ""},
            {"JAGE_RHI_GPUARCHIVER_CONTEND_LOCK", ""},
            {"JAGE_RHI_GPUARCHIVER_CHECK_CACHE", owned_cache},
            {"JAGE_RHI_GPUARCHIVER_EXPECT_COUNT", "1"},
        };
        p::ProcessResult owned_res;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, owned_exe, child_args, owned_res, {}, owned_env));
        if (owned_res.exit_code != 0) std::printf("    owned child exit=%d stdout=%s stderr=%s\n", owned_res.exit_code, owned_res.stdout_text.c_str(), owned_res.stderr_text.c_str());
        JAGE_CHECK(owned_res.exit_code == 0);
        const bool pre_kept = p::exists(pre_existing);
        const std::size_t owned_left = count_gpuarchiver(owned_cache);
        std::printf("    owned bundle with preexisting sentinel: pre_kept=%d gpuarchiver-* left=%zu\n", pre_kept ? 1 : 0, owned_left);
        JAGE_CHECK(pre_kept && owned_left == 1);
    }
    JAGE_CHECK(p::remove_directory(pre_existing));
    {
        const std::string owned_pipe2 = p::join(work, "pipe-owned-clean");
        const std::pair<std::string, std::string> owned_env2[] = {
            {"JAGE_RHI_GPUARCHIVER_CHILD", "1"},
            {"JAGE_RHI_GPUARCHIVER_PIPE_DIR", owned_pipe2},
            {"JAGE_RHI_GPUARCHIVER_READY_FILE", ""},
            {"JAGE_RHI_GPUARCHIVER_CONTEND_LOCK", ""},
            {"JAGE_RHI_GPUARCHIVER_CHECK_CACHE", owned_cache},
            {"JAGE_RHI_GPUARCHIVER_EXPECT_COUNT", "0"},
        };
        p::ProcessResult owned_res2;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, owned_exe, child_args, owned_res2, {}, owned_env2));
        if (owned_res2.exit_code != 0) std::printf("    owned clean child exit=%d stdout=%s stderr=%s\n", owned_res2.exit_code, owned_res2.stdout_text.c_str(), owned_res2.stderr_text.c_str());
        JAGE_CHECK(owned_res2.exit_code == 0);
        const std::size_t owned_left = count_gpuarchiver(owned_cache);
        std::printf("    owned bundle gpuarchiver-* left: %zu\n", owned_left);
        JAGE_CHECK(owned_left == 0);
    }
    // Metal also makes an archive's folder while pipelines are added, before any flush: the flush and the teardown remove it too.
    {
        const std::pair<std::string, std::string> formats_env[] = {
            {"JAGE_RHI_GPUARCHIVER_CHILD", "1"},
            {"JAGE_RHI_GPUARCHIVER_PIPE_DIR", p::join(work, "pipe-owned-formats")},
            {"JAGE_RHI_GPUARCHIVER_FORMATS", "1"},
            {"JAGE_RHI_GPUARCHIVER_READY_FILE", ""},
            {"JAGE_RHI_GPUARCHIVER_CONTEND_LOCK", ""},
            {"JAGE_RHI_GPUARCHIVER_CHECK_CACHE", owned_cache},
            {"JAGE_RHI_GPUARCHIVER_EXPECT_COUNT", "0"},
        };
        p::ProcessResult formats_res;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, owned_exe, child_args, formats_res, {}, formats_env));
        std::printf("%s", formats_res.stdout_text.c_str());
        if (formats_res.exit_code != 0) std::printf("    owned formats child exit=%d stderr=%s\n", formats_res.exit_code, formats_res.stderr_text.c_str());
        JAGE_CHECK(formats_res.exit_code == 0);
        const std::size_t owned_left = count_gpuarchiver(owned_cache);
        std::printf("    owned bundle after pipelines in BGRA formats: gpuarchiver-* left=%zu\n", owned_left);
        JAGE_CHECK(owned_left == 0);
    }
    // An end without destructors (platform::exit_now, the player's fatal exits) removes the folders its adds made as well.
    {
        const std::pair<std::string, std::string> exit_env[] = {
            {"JAGE_RHI_GPUARCHIVER_CHILD", "1"},
            {"JAGE_RHI_GPUARCHIVER_PIPE_DIR", p::join(work, "pipe-owned-exit-now")},
            {"JAGE_RHI_GPUARCHIVER_FORMATS", "exit-now"},
            {"JAGE_RHI_GPUARCHIVER_READY_FILE", ""},
            {"JAGE_RHI_GPUARCHIVER_CONTEND_LOCK", ""},
            {"JAGE_RHI_GPUARCHIVER_CHECK_CACHE", owned_cache},
        };
        p::ProcessResult exit_res;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, owned_exe, child_args, exit_res, {}, exit_env));
        std::printf("%s", exit_res.stdout_text.c_str());
        if (exit_res.exit_code != 0) std::printf("    owned exit_now child exit=%d stderr=%s\n", exit_res.exit_code, exit_res.stderr_text.c_str());
        JAGE_CHECK(exit_res.exit_code == 0 && exit_res.stdout_text.find("child left with exit_now") != std::string::npos);
        const std::size_t taken_at = exit_res.stdout_text.find("no teardown, taken=");
        const unsigned long long taken = taken_at == std::string::npos ? 0 : std::strtoull(exit_res.stdout_text.c_str() + taken_at + 19, nullptr, 10);
        JAGE_CHECK(taken >= 1);
        const std::size_t owned_left = count_gpuarchiver(owned_cache);
        std::printf("    owned bundle after exit_now: gpuarchiver-* left=%zu\n", owned_left);
        JAGE_CHECK(owned_left == 0);
    }

    // Bug: a device held to a call's folders, as in an MCP server, could not look into Metal's folder and left the one made for its archive.
    for (const char* formats : {"1", "exit-now"}) {
        const std::string pipes = p::join(work, std::string("pipe-owned-confined-") + formats);
        JAGE_CHECK(p::create_directories(pipes));
        const std::pair<std::string, std::string> confined_env[] = {
            {"JAGE_RHI_GPUARCHIVER_CHILD", "confined"},
            {"JAGE_RHI_GPUARCHIVER_PIPE_DIR", pipes},
            {"JAGE_RHI_GPUARCHIVER_FORMATS", formats},
            {"JAGE_RHI_GPUARCHIVER_READY_FILE", ""},
            {"JAGE_RHI_GPUARCHIVER_CONTEND_LOCK", ""},
            {"JAGE_RHI_GPUARCHIVER_CHECK_CACHE", std::string_view(formats) == "exit-now" ? owned_cache : std::string()},
        };
        p::ProcessResult confined_res;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, owned_exe, child_args, confined_res, {}, confined_env));
        if (confined_res.exit_code != 0) std::printf("    confined child exit=%d stdout=%s stderr=%s\n", confined_res.exit_code, confined_res.stdout_text.c_str(), confined_res.stderr_text.c_str());
        const std::size_t confined_left = count_gpuarchiver(owned_cache);
        std::printf("    owned bundle after a confined device (%s): gpuarchiver-* left=%zu\n", formats, confined_left);
        JAGE_CHECK(confined_res.exit_code == 0 && confined_left == 0);
        if (std::string_view(formats) == "1") JAGE_CHECK(!(confined_res.stdout_text + confined_res.stderr_text).contains(p::join(owned_cache, "com.apple.gpuarchiver")));
        else JAGE_CHECK(confined_res.stdout_text.contains("no teardown, taken=1"));
    }

    // A process that ends without any cleanup leaves its folder, and the folder names its maker: the process, its executable and its temp folder.
    {
        const std::pair<std::string, std::string> killed_env[] = {
            {"JAGE_RHI_GPUARCHIVER_CHILD", "1"},
            {"JAGE_RHI_GPUARCHIVER_PIPE_DIR", p::join(work, "pipe-owned-killed")},
            {"JAGE_RHI_GPUARCHIVER_FORMATS", "killed"},
            {"JAGE_RHI_GPUARCHIVER_READY_FILE", ""},
            {"JAGE_RHI_GPUARCHIVER_CONTEND_LOCK", ""},
            {"JAGE_RHI_GPUARCHIVER_CHECK_CACHE", owned_cache},
        };
        p::ProcessResult killed_res;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, owned_exe, child_args, killed_res, {}, killed_env));
        std::printf("%s", killed_res.stdout_text.c_str());
        JAGE_CHECK(killed_res.exit_code == 0 && killed_res.stdout_text.find("child ended as a killed process does") != std::string::npos);
        std::vector<p::FileInfo> entries;
        JAGE_CHECK(p::list_directory(p::join(owned_cache, "com.apple.gpuarchiver"), entries));
        std::size_t leftovers = 0;
        for (const p::FileInfo& e : entries) {
            if (!e.directory || !e.name.starts_with("gpuarchiver-")) continue;
            ++leftovers;
            const std::string folder = p::join(p::join(owned_cache, "com.apple.gpuarchiver"), e.name);
            std::string note;
            JAGE_CHECK(p::read_text(p::join(folder, std::string(r::metal_cache::kOwnerFile)), note));
            std::printf("    leftover %s names its maker: %s\n", e.name.c_str(), note.c_str());
            JAGE_CHECK(note.find("pid=" + std::to_string(killed_res.pid) + "\n") != std::string::npos);
            JAGE_CHECK(note.find("\nexe=" + owned_exe + "\n") != std::string::npos || note.find("/Owned.app/Contents/MacOS/jage_rhi_tests\n") != std::string::npos);
            JAGE_CHECK(note.find("\ntmp=" + p::temp_directory() + "\n") != std::string::npos);
            (void)p::remove_directory(folder);
        }
        std::printf("    owned bundle after a process ended without cleanup: gpuarchiver-* left=%zu\n", leftovers);
        JAGE_CHECK(leftovers == 1);
    }

    // Four concurrent processes forced to contend on .jage-gpuarchiver.lock all wait, serialize, and leave 0 gpuarchiver-* folders.
    {
        const std::string ga_dir = p::join(owned_cache, "com.apple.gpuarchiver");
        const std::string ga_lock = p::join(ga_dir, ".jage-gpuarchiver.lock");
        JAGE_CHECK(p::create_directories(ga_dir));
        // the adds take the lock too: the children render first and contend once the parent holds it
        const std::string go_file = p::join(work, "contend-go");
        std::vector<std::string> ready_files(4), rendered_files(4);
        std::vector<jage::test::Thread> workers;
        std::atomic<int> failures{0};
        std::atomic<int> waited{0};
        for (int i = 0; i < 4; ++i) {
            ready_files[static_cast<std::size_t>(i)] = p::join(work, "ready-" + std::to_string(i));
            rendered_files[static_cast<std::size_t>(i)] = p::join(work, "rendered-" + std::to_string(i));
            workers.emplace_back([&, i] {
                const std::string pdir = p::join(work, "pipe-conc-" + std::to_string(i));
                const std::pair<std::string, std::string> cenv[] = {
                    {"JAGE_RHI_GPUARCHIVER_CHILD", "1"},
                    {"JAGE_RHI_GPUARCHIVER_PIPE_DIR", pdir},
                    {"JAGE_RHI_GPUARCHIVER_RENDERED_FILE", rendered_files[static_cast<std::size_t>(i)]},
                    {"JAGE_RHI_GPUARCHIVER_CONTEND_GO", go_file},
                    {"JAGE_RHI_GPUARCHIVER_READY_FILE", ready_files[static_cast<std::size_t>(i)]},
                    {"JAGE_RHI_GPUARCHIVER_CONTEND_LOCK", ga_lock},
                    {"JAGE_RHI_GPUARCHIVER_CHECK_CACHE", ""},
                    {"JAGE_RHI_GPUARCHIVER_EXPECT_COUNT", ""},
                };
                p::ProcessResult cres;
                if (!p::run_process(p::ProgramClass::Engine, owned_exe, child_args, cres, {}, cenv) || cres.exit_code != 0) {
                    failures.fetch_add(1);
                } else if (cres.stdout_text.find("contending child probe_ewouldblock=1 ") != std::string::npos) {
                    waited.fetch_add(1);
                }
            });
        }
        const auto all_exist = [&](const std::vector<std::string>& files) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (std::chrono::steady_clock::now() < deadline) {
                int present = 0;
                for (const std::string& f : files) if (p::exists(f)) ++present;
                if (present == 4) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return false;
        };
        JAGE_CHECK(all_exist(rendered_files));
        const int lock_fd = ::open(ga_lock.c_str(), O_CREAT | O_RDONLY | O_CLOEXEC, 0644);
        JAGE_CHECK(lock_fd >= 0);
        int lrc = -1;
        if (lock_fd >= 0) {
            while ((lrc = ::flock(lock_fd, LOCK_EX)) != 0 && errno == EINTR) {}
        }
        JAGE_CHECK(lrc == 0);
        JAGE_CHECK(p::write_text(go_file, "go"));
        const bool all_ready = all_exist(ready_files);
        JAGE_CHECK(all_ready);
        if (all_ready) std::this_thread::sleep_for(std::chrono::milliseconds(80));
        if (lock_fd >= 0) ::close(lock_fd);
        for (jage::test::Thread& t : workers) t.join();
        const std::size_t conc_left = count_gpuarchiver(owned_cache);
        std::printf("    4 concurrent owned children: failures=%d waited=%d gpuarchiver-* left=%zu\n", failures.load(), waited.load(), conc_left);
        JAGE_CHECK(failures.load() == 0 && waited.load() == 4 && conc_left == 0);
    }

    // Cross-process .jage-live lock probe: held LOCK_SH across MetalDevice lifetime and dev.reset(), released on process exit.
    {
        const std::string live_lock = p::join(owned_cache, ".jage-live");
        const std::string hold_ready = p::join(work, "live-hold-ready");
        const std::string hold_go = p::join(work, "live-hold-go");
        const std::string live_pipe = p::join(work, "pipe-live-lock");
        p::ProcessResult live_res;
        bool started = false;
        jage::test::Thread holder([&] {
            const std::pair<std::string, std::string> lenv[] = {
                {"JAGE_RHI_GPUARCHIVER_CHILD", "1"},
                {"JAGE_RHI_GPUARCHIVER_PIPE_DIR", live_pipe},
                {"JAGE_RHI_GPUARCHIVER_READY_FILE", ""},
                {"JAGE_RHI_GPUARCHIVER_CONTEND_LOCK", ""},
                {"JAGE_RHI_GPUARCHIVER_CHECK_CACHE", ""},
                {"JAGE_RHI_GPUARCHIVER_EXPECT_COUNT", ""},
                {"JAGE_RHI_GPUARCHIVER_LIVE_LOCK", live_lock},
                {"JAGE_RHI_GPUARCHIVER_HOLD_READY", hold_ready},
                {"JAGE_RHI_GPUARCHIVER_HOLD_GO", hold_go},
            };
            started = p::run_process(p::ProgramClass::Engine, owned_exe, child_args, live_res, {}, lenv);
        });
        const auto live_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!p::exists(hold_ready) && std::chrono::steady_clock::now() < live_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        JAGE_CHECK(p::exists(hold_ready));
        bool parent_blocked = false;
        if (p::exists(hold_ready)) {
            const int lfd = ::open(live_lock.c_str(), O_RDONLY | O_CLOEXEC);
            JAGE_CHECK(lfd >= 0);
            if (lfd >= 0) {
                const int rc = ::flock(lfd, LOCK_EX | LOCK_NB);
                const int err = errno;
                ::close(lfd);
                parent_blocked = (rc != 0 && err == EWOULDBLOCK);
            }
        }
        JAGE_CHECK(p::write_text(hold_go, "go"));
        holder.join();
        JAGE_CHECK(started && live_res.exit_code == 0);
        bool parent_unlocked = false;
        {
            const int lfd = ::open(live_lock.c_str(), O_RDONLY | O_CLOEXEC);
            JAGE_CHECK(lfd >= 0);
            if (lfd >= 0) {
                const int rc = ::flock(lfd, LOCK_EX | LOCK_NB);
                ::close(lfd);
                parent_unlocked = (rc == 0);
            }
        }
        std::printf("    parent .jage-live probe: blocked_while_alive=%d unlocked_after_exit=%d\n", parent_blocked ? 1 : 0, parent_unlocked ? 1 : 0);
        JAGE_CHECK(parent_blocked && parent_unlocked);
    }

    // Foreign bundle (no JageBuildId): skips cleanup completely and preserves any existing gpuarchiver-* sentinel.
    const std::string foreign_exe = make_bundle("Foreign", foreign_id, false);
    JAGE_CHECK(!foreign_exe.empty());
    const std::string sentinel = p::join(p::join(foreign_cache, "com.apple.gpuarchiver"), "gpuarchiver-sentinel");
    JAGE_CHECK(p::create_directories(sentinel));
    const std::string foreign_pipe = p::join(work, "pipe-foreign");
    const std::pair<std::string, std::string> foreign_env[] = {
        {"JAGE_RHI_GPUARCHIVER_CHILD", "1"},
        {"JAGE_RHI_GPUARCHIVER_PIPE_DIR", foreign_pipe},
        {"JAGE_RHI_GPUARCHIVER_READY_FILE", ""},
        {"JAGE_RHI_GPUARCHIVER_CONTEND_LOCK", ""},
        {"JAGE_RHI_GPUARCHIVER_CHECK_CACHE", ""},
        {"JAGE_RHI_GPUARCHIVER_EXPECT_COUNT", ""},
        {"JAGE_RHI_GPUARCHIVER_LIVE_LOCK", ""},
        {"JAGE_RHI_GPUARCHIVER_HOLD_READY", ""},
        {"JAGE_RHI_GPUARCHIVER_HOLD_GO", ""},
    };
    p::ProcessResult foreign_res;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, foreign_exe, child_args, foreign_res, {}, foreign_env));
    JAGE_CHECK(foreign_res.exit_code == 0);
    const bool sentinel_kept = p::exists(sentinel);
    const std::size_t foreign_left = count_gpuarchiver(foreign_cache);
    const bool foreign_live_lock = p::exists(p::join(foreign_cache, ".jage-live"));
    if (foreign_left < 2) std::printf("    Metal created no gpuarchiver folder; nothing to remove (count=%zu)\n", foreign_left);
    std::printf("    foreign bundle sentinel_kept=%d gpuarchiver-* count=%zu live_lock=%d\n", sentinel_kept ? 1 : 0, foreign_left, foreign_live_lock ? 1 : 0);
    JAGE_CHECK(sentinel_kept && foreign_left >= 2 && !foreign_live_lock);
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// Mac Catalyst keeps Metal's archiver folder as macOS does: the window makes com.apple.gpuarchiver and removes only what appeared in it.
JAGE_TEST(gpuarchiver, macos_and_catalyst_make_the_archiver_folder_and_remove_what_metal_made_in_the_window) {
#if defined(__APPLE__)
    std::string child_mode;
    if (p::get_env("JAGE_RHI_GPUARCHIVER_CHILD", child_mode) && !child_mode.empty()) return;
    using r::metal_cache::AppleSystem;
    JAGE_CHECK(r::metal_cache::keeps_gpuarchiver(AppleSystem::MacOS));
    JAGE_CHECK(r::metal_cache::keeps_gpuarchiver(AppleSystem::Catalyst));
    JAGE_CHECK(!r::metal_cache::keeps_gpuarchiver(AppleSystem::Ios));
    JAGE_CHECK(!r::metal_cache::keeps_gpuarchiver(AppleSystem::IosSimulator));
    JAGE_CHECK(r::metal_cache::this_system() == AppleSystem::MacOS);
    const jage::test::TempDir tmp("gpuarchiver-window");
    const std::string bundle = tmp.child("de.silentfuture.jage-test.testgame");
    const std::string archiver = p::join(bundle, "com.apple.gpuarchiver");
    JAGE_CHECK(!p::exists(archiver));
    std::unordered_set<std::string> made;
    {
        const r::metal_cache::GpuArchiverWindow empty_window("");
        JAGE_CHECK(!empty_window.locked() && empty_window.dir().empty());
    }
    {
        const r::metal_cache::GpuArchiverWindow window(bundle);
        JAGE_CHECK(window.locked() && window.dir() == archiver && p::is_directory(archiver));
        JAGE_CHECK(p::create_directories(p::join(archiver, "gpuarchiver-made")) && p::write_text(p::join(archiver, "gpuarchiver-made/f"), "x"));
        window.take_made(made);
    }
    JAGE_CHECK(made.size() == 1 && made.contains("gpuarchiver-made"));
    {
        const r::metal_cache::GpuArchiverWindow window(bundle);
        JAGE_CHECK(window.locked());
        JAGE_CHECK(p::create_directories(p::join(archiver, "gpuarchiver-other")));
        r::metal_cache::remove_gpuarchiver_folders(window.dir(), made);
    }
    JAGE_CHECK(made.empty() && !p::exists(p::join(archiver, "gpuarchiver-made")) && p::exists(p::join(archiver, "gpuarchiver-other")));
    JAGE_CHECK(r::metal_cache::made_folders(archiver).empty());
    // what a window took and no remove reached is the exit cleanup's; a folder no window took stays
    {
        const r::metal_cache::GpuArchiverWindow window(bundle);
        JAGE_CHECK(p::create_directories(p::join(archiver, "gpuarchiver-abrupt")));
        window.take_made(made);
    }
    JAGE_CHECK(made.size() == 1 && r::metal_cache::made_folders(archiver) == made);
    r::metal_cache::remove_made_folders_now();
    JAGE_CHECK(!p::exists(p::join(archiver, "gpuarchiver-abrupt")) && p::exists(p::join(archiver, "gpuarchiver-other")) && r::metal_cache::made_folders(archiver).empty());
    // Bug: a window that could not list the folder when it opened took the folders of other processes for its own
    made.clear();
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/com.apple.gpuarchiver"); });
    const r::metal_cache::GpuArchiverWindow blind(bundle);
    p::detail::set_listing_fault(nullptr);
    blind.take_made(made);
    JAGE_CHECK(blind.locked() && made.empty() && r::metal_cache::made_folders(archiver).empty());
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// Mac Catalyst's Metal makes no pipeline from an archive it stored, so that device keeps none; the other Apple systems keep theirs.
JAGE_TEST(gpuarchiver, mac_catalyst_keeps_no_binary_archive) {
#if defined(__APPLE__)
    using r::metal_cache::AppleSystem;
    JAGE_CHECK(!r::metal_cache::uses_binary_archives(AppleSystem::Catalyst));
    JAGE_CHECK(r::metal_cache::uses_binary_archives(AppleSystem::MacOS));
    JAGE_CHECK(r::metal_cache::uses_binary_archives(AppleSystem::Ios));
    JAGE_CHECK(r::metal_cache::uses_binary_archives(AppleSystem::IosSimulator));
    JAGE_CHECK(r::metal_cache::uses_binary_archives(r::metal_cache::this_system()));
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// The suite on a machine without a graphics driver, as the night's sanitizer lanes run it: every case skips, none fails.
JAGE_TEST(reference, every_case_skips_on_a_machine_without_a_graphics_driver) {
    std::string hidden;
    if (p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", hidden) && hidden == "1") return;
    if (!p::has(p::Capability::ProcessLaunch)) {
        const p::CapabilityInfo info = p::capability(p::Capability::ProcessLaunch);
        std::printf("    process launch unavailable (%.*s): skipped\n", static_cast<int>(info.reason.size()), info.reason.data());
        return;
    }
    const std::string_view args[] = {"reference"};
    const std::pair<std::string, std::string> env[] = {{"JAGE_RHI_NO_NATIVE_DEVICE", "1"}};
    p::ProcessResult res;
    if (!p::run_process(p::ProgramClass::Engine, p::executable_path(), args, res, {}, env)) {
        jage::test::check(false, "the suite's child run without a driver could not start: " + p::executable_path());
        return;
    }
    if (res.exit_code != 0) {
        std::size_t at = 0;
        while ((at = res.stdout_text.find("FAIL ", at)) != std::string::npos) {
            const std::size_t end = res.stdout_text.find('\n', at);
            std::printf("    without a driver: %s\n", res.stdout_text.substr(at, end - at).c_str());
            at = end;
        }
    }
    JAGE_CHECK(res.exit_code == 0);
}

JAGE_TEST(reference_no_launch_child, run) {
    std::string flag;
    if (!p::get_env("JAGE_TEST_NO_PROCESS_LAUNCH", flag) || flag != "1") return;
    const p::Adapter no_launch{
        p::AdapterInfo{p::PlatformId::External, "NoLaunch", "no-launch", "", true, false, 1.0f},
        [](p::Capability c) -> p::CapabilityInfo {
            if (c == p::Capability::ProcessLaunch) return {false, "test", "the platform cannot start processes"};
            return {false, "test", "unavailable"};
        },
        p::WriteBudget{},
    };
    p::register_adapter(no_launch);
    jage_test_reference_every_case_skips_on_a_machine_without_a_graphics_driver();
}

// On a platform without Capability::ProcessLaunch, every_case_skips skips cleanly without spawning a child process.
JAGE_TEST(reference, every_case_skips_skips_when_platform_cannot_start_processes) {
    std::string hidden;
    if (p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", hidden) && hidden == "1") return;
    if (!p::has(p::Capability::ProcessLaunch)) return;
    const std::string_view args[] = {"reference_no_launch_child"};
    const std::pair<std::string, std::string> env[] = {{"JAGE_TEST_NO_PROCESS_LAUNCH", "1"}};
    p::ProcessResult res;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, res, {}, env));
    JAGE_CHECK(res.exit_code == 0 && res.stdout_text.find("process launch unavailable (the platform cannot start processes): skipped") != std::string::npos);
}

// D32FloatS8 writes stencil, tests Equal, reuses one pipeline across dynamic set_stencil_reference values, and serializes in SFPIPE04.
JAGE_TEST(reference, stencil_writes_tests_and_dynamic_ref_reuses_one_pipeline) {
    r::DeviceDesc dd = suite_desc();
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == r::Backend::Null) { (void)jage::test::require_graphics_device(false, "stencil test"); return; }
    if (!dev->supports_format(r::Format::D32FloatS8, r::TextureUsage::DepthStencil)) { std::printf("    device lacks D32FloatS8: skipped\n"); return; }
    std::vector<r::ShaderBinding> vb, fb;
    const jage::shaders::Target target = r::shader_target(*dev);
    std::unique_ptr<r::ShaderObject> vs = r::testing::flat_shader(*dev, target, "vsMain", r::ShaderStage::Vertex, vb);
    std::unique_ptr<r::ShaderObject> fs = r::testing::flat_shader(*dev, target, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (vs == nullptr || fs == nullptr) return;

    struct V { float x, y, z; };
    const V verts[] = {
        {-1.0f, -1.0f, 0.5f}, {0.0f, -1.0f, 0.5f}, {0.0f, 1.0f, 0.5f}, {-1.0f, -1.0f, 0.5f}, {0.0f, 1.0f, 0.5f}, {-1.0f, 1.0f, 0.5f},
        {0.0f, -1.0f, 0.5f}, {1.0f, -1.0f, 0.5f}, {1.0f, 1.0f, 0.5f}, {0.0f, -1.0f, 0.5f}, {1.0f, 1.0f, 0.5f}, {0.0f, 1.0f, 0.5f},
        {-1.0f, -1.0f, 0.5f}, {1.0f, -1.0f, 0.5f}, {1.0f, 1.0f, 0.5f}, {-1.0f, -1.0f, 0.5f}, {1.0f, 1.0f, 0.5f}, {-1.0f, 1.0f, 0.5f},
    };
    r::BufferDesc vbd;
    vbd.size = sizeof verts;
    vbd.usage = r::BufferUsage::Vertex;
    vbd.memory = r::MemoryKind::Device;
    vbd.name = "stencil-vb";
    const r::BufferHandle vbuf = dev->create_buffer(vbd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(verts), sizeof verts));

    r::TextureDesc ctd;
    ctd.width = ctd.height = 8;
    ctd.format = r::Format::RGBA8Unorm;
    ctd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    ctd.name = "stencil-color";
    const r::TextureHandle color = dev->create_texture(ctd);

    r::TextureDesc dtd;
    dtd.width = dtd.height = 8;
    dtd.format = r::Format::D32FloatS8;
    dtd.usage = r::TextureUsage::DepthStencil;
    dtd.name = "stencil-depth";
    const r::TextureHandle depth = dev->create_texture(dtd);

    const std::uint32_t pitch = r::texture_copy_pitch(8 * 4);
    r::BufferDesc rbd;
    rbd.size = static_cast<std::uint64_t>(pitch) * 8;
    rbd.memory = r::MemoryKind::Readback;
    rbd.usage = r::BufferUsage::CopyDest;
    rbd.name = "stencil-readback";
    const r::BufferHandle readback = dev->create_buffer(rbd);

    const r::VertexAttribute attr{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout vbl{12, false, false};
    r::GraphicsPipelineDesc write_pd;
    write_pd.vertex = vs.get();
    write_pd.fragment = fs.get();
    write_pd.attributes = std::span<const r::VertexAttribute>(&attr, 1);
    write_pd.vertex_buffers = std::span<const r::VertexBufferLayout>(&vbl, 1);
    write_pd.color_formats[0] = r::Format::RGBA8Unorm;
    write_pd.depth_format = r::Format::D32FloatS8;
    write_pd.depth.test = true;
    write_pd.depth.write = true;
    write_pd.depth.compare = r::CompareOp::LessEqual;
    write_pd.depth.stencil.enabled = true;
    write_pd.depth.stencil.compare = r::CompareOp::Always;
    write_pd.depth.stencil.pass = r::StencilOp::Replace;
    write_pd.depth.stencil.read_mask = 0xFF;
    write_pd.depth.stencil.write_mask = 0xFF;
    write_pd.raster.cull = r::CullMode::None;
    write_pd.name = "stencil-write";

    r::GraphicsPipelineDesc test_pd = write_pd;
    test_pd.depth.test = false;
    test_pd.depth.write = false;
    test_pd.depth.stencil.compare = r::CompareOp::Equal;
    test_pd.depth.stencil.pass = r::StencilOp::Keep;
    test_pd.depth.stencil.write_mask = 0;
    test_pd.name = "stencil-test";

    r::GraphicsPipelineDesc plain_pd = test_pd;
    plain_pd.depth.stencil = {};
    plain_pd.blend[0].write_mask = 0;
    plain_pd.name = "stencil-non-stencil";

    r::record_pipelines(true);
    const r::PipelineHandle p_write = dev->create_graphics_pipeline(write_pd);
    const r::PipelineHandle p_test = dev->create_graphics_pipeline(test_pd);
    r::record_pipelines(false);
    const r::PipelineHandle p_plain = dev->create_graphics_pipeline(plain_pd);
    JAGE_CHECK(p_write.valid() && p_test.valid() && p_plain.valid());

    const std::vector<std::uint8_t> recorded = r::recorded_pipelines();
    const std::vector<r::ListedPipeline> listed = r::describe_pipeline_list(recorded);
    JAGE_CHECK(listed.size() == 2 && listed[0].stencil_enabled && listed[1].stencil_enabled);
    if (listed.size() == 2) JAGE_CHECK(r::listed_pipeline_line(listed[0]).find(", stencil") != std::string::npos);

    struct Push { float color[4]; float offset[4]; };
    auto push_bytes = [](const Push& p) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&p), sizeof p); };

    struct Capture {
        std::mutex mutex;
        std::vector<std::string> errors;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
        Capture() {
            prev = jage::core::diagnostic_sink(&prev_user);
            jage::core::set_diagnostic_sink(&sink, this);
        }
        ~Capture() { jage::core::set_diagnostic_sink(prev, prev_user); }
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto* self = static_cast<Capture*>(user);
            if (d.severity == jage::core::Severity::Error && d.subsystem == "rhi") {
                std::lock_guard lock(self->mutex);
                self->errors.emplace_back(d.message);
            }
            if (self->prev != nullptr) self->prev(d, self->prev_user);
        }
    } capture;

    dev->begin_frame();
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "stencil-test");
    cl->begin();
    const r::TextureBarrier pre[] = {
        {color, r::ResourceState::Common, r::ResourceState::RenderTarget},
        {depth, r::ResourceState::Common, r::ResourceState::DepthWrite}};
    cl->barrier(pre, {});
    r::RenderPassDesc rp;
    rp.name = "stencil-pass";
    rp.color_count = 1;
    rp.colors[0].texture = color;
    rp.colors[0].load = r::LoadOp::Clear;
    rp.colors[0].store = r::StoreOp::Store;
    rp.depth.texture = depth;
    rp.depth.load = r::LoadOp::Clear;
    rp.depth.store = r::StoreOp::Store;
    rp.depth.clear_depth = 1.0f;
    rp.depth.clear_stencil = 0;
    cl->begin_render_pass(rp);
    cl->set_viewport(r::Viewport{0, 0, 8, 8, 0, 1});
    cl->set_scissor(r::Rect{0, 0, 8, 8});
    cl->set_vertex_buffer(0, vbuf, 0);
    // One write pipeline writes two distinct stencil references via dynamic set_stencil_reference.
    cl->set_pipeline(p_write);
    const Push base{{0.1f, 0.1f, 0.2f, 1.0f}, {0, 0, 0, 0}};
    cl->push_constants(push_bytes(base));
    cl->set_stencil_reference(8);
    cl->draw(6, 1, 0, 0);
    cl->set_stencil_reference(12);
    cl->draw(6, 1, 6, 0);
    // Stencil draw (ref 8) -> non-stencil pipeline draw -> stencil draw (ref 8 without re-calling set_stencil_reference).
    cl->set_pipeline(p_test);
    const Push dim_green{{0.0f, 0.4f, 0.0f, 1.0f}, {0, 0, 0, 0}};
    cl->push_constants(push_bytes(dim_green));
    cl->set_stencil_reference(8);
    cl->draw(6, 1, 12, 0);
    cl->set_pipeline(p_plain);
    cl->push_constants(push_bytes(base));
    cl->draw(6, 1, 12, 0);
    cl->set_pipeline(p_test);
    const Push green{{0.0f, 1.0f, 0.0f, 1.0f}, {0, 0, 0, 0}};
    cl->push_constants(push_bytes(green));
    cl->draw(6, 1, 12, 0);
    const Push red{{1.0f, 0.0f, 0.0f, 1.0f}, {0, 0, 0, 0}};
    cl->push_constants(push_bytes(red));
    cl->set_stencil_reference(12);
    cl->draw(6, 1, 12, 0);
    cl->end_render_pass();
    const r::TextureBarrier post[] = {{color, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
    cl->barrier(post, {});
    r::TextureRegion all;
    cl->copy_texture_to_buffer(color, all, readback, 0, pitch);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    const auto* mapped = static_cast<const std::uint8_t*>(dev->map(readback));
    JAGE_CHECK(mapped != nullptr);
    if (mapped != nullptr) {
        const std::uint8_t* left = mapped + static_cast<std::size_t>(4) * pitch + 2 * 4;
        const std::uint8_t* right = mapped + static_cast<std::size_t>(4) * pitch + 6 * 4;
        std::printf("    stencil left=(%u,%u,%u) right=(%u,%u,%u)\n", left[0], left[1], left[2], right[0], right[1], right[2]);
        JAGE_CHECK(left[0] < 20 && left[1] > 230 && left[2] < 20);
        JAGE_CHECK(right[0] > 230 && right[1] < 20 && right[2] < 20);
    }
    dev->unmap(readback);
    dev->end_frame();
    dev->wait_idle();
    dev->destroy_command_list(cl);
    for (const r::PipelineHandle h : {p_write, p_test, p_plain}) dev->destroy(h);
    dev->destroy(readback);
    dev->destroy(depth);
    dev->destroy(color);
    dev->destroy(vbuf);
    // this device's own messages: the process count holds the ones an earlier test provokes on purpose
    JAGE_CHECK(capture.errors.empty());
    JAGE_CHECK(vulkan_validation_messages(*dev) == 0);
}

namespace {
// Metal's shader validation frees part of a new device's memory on its own thread: measure once the counter holds still.
bool settled_allocated_bytes(const r::Device& dev, std::uint64_t& value) {
    value = dev.allocated_bytes();
    if (dev.capabilities().backend != r::Backend::Metal) return true;
    const std::uint64_t first = value;
    using clock = std::chrono::steady_clock;
    const clock::time_point give_up = clock::now() + std::chrono::seconds(10);
    int unchanged = 0;
    while (unchanged < 40) {
        if (clock::now() >= give_up) {
            std::printf("    the device's allocated bytes did not hold still over 40 reads 5 ms apart within 10 s (first %llu, last %llu)\n", static_cast<unsigned long long>(first), static_cast<unsigned long long>(value));
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const std::uint64_t now = dev.allocated_bytes();
        if (now == value) ++unchanged;
        else { value = now; unchanged = 0; }
    }
    return true;
}
}  // namespace

JAGE_TEST(reference, a_new_device_s_allocated_bytes_hold_still_once_settled_and_the_report_reads_them) {
    r::DeviceDesc dd;
    dd.name = "rhi-allocated-settle";
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "allocated bytes settle");
    if (dev == nullptr) return;
    std::uint64_t settled = 0;
    const bool held = settled_allocated_bytes(*dev, settled);
    JAGE_CHECK(held);
    if (!held) return;
    const jage::core::MemoryReport report = jage::core::memory_report();
    std::uint64_t moved = 0;
    for (int i = 0; i < 20; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (dev->allocated_bytes() != settled) ++moved;
    }
    std::printf("    settled at %llu bytes, the report %llu, %llu of 20 later reads moved\n", static_cast<unsigned long long>(settled), static_cast<unsigned long long>(report.device_allocated), static_cast<unsigned long long>(moved));
    JAGE_CHECK(settled > 0 && report.device_allocated == settled && moved == 0);
}

JAGE_TEST(reference, allocated_bytes_and_memory_report_reflect_a_16_mib_texture_and_buffers_created) {
    r::DeviceDesc dd;
    dd.name = "rhi-allocated-bytes";
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "allocated bytes and buffers_created");
    if (dev == nullptr) return;
    constexpr std::uint64_t k16MiB = 16ull << 20;
    std::uint64_t before = 0;
    const bool held = settled_allocated_bytes(*dev, before);
    JAGE_CHECK(held);
    if (!held) return;
    const jage::core::MemoryReport before_report = jage::core::memory_report();
    JAGE_CHECK(before > 0 && before_report.device_source != "none" && before_report.device_allocated >= before);

    r::TextureDesc td;
    td.width = 2048;
    td.height = 2048;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest;
    td.name = "mem-16m";
    const r::TextureHandle big = dev->create_texture(td);
    JAGE_CHECK(big.valid());
    const std::uint64_t after = dev->allocated_bytes();
    std::uint64_t row_bytes = 0;
    for (const r::MemoryUse& u : dev->memory_by_name())
        if (u.name == "mem-16m" && !u.deferred) row_bytes += u.bytes;
    const jage::core::MemoryReport after_report = jage::core::memory_report();
    std::uint64_t report_row_bytes = 0;
    for (const jage::core::MemoryRow& row : after_report.rows)
        if (row.name == "mem-16m" && row.kind == jage::core::MemoryKind::Device && !row.deferred) report_row_bytes += row.bytes;
    JAGE_CHECK(row_bytes >= k16MiB && report_row_bytes == row_bytes);
    if (dev->capabilities().backend != r::Backend::Vulkan) JAGE_CHECK(after >= before + k16MiB);
    else JAGE_CHECK(after >= before && after >= k16MiB);
    JAGE_CHECK(after_report.device_allocated >= after);

    {
        r::DeviceDesc dd2;
        dd2.name = "rhi-allocated-bytes-second";
        dd2.backend = dev->capabilities().backend;
        std::unique_ptr<r::Device> dev2 = jage::test::create_native_device(dd2, "allocated bytes second device");
        std::uint64_t settled2 = 0;
        const bool held2 = dev2 != nullptr && settled_allocated_bytes(*dev2, settled2);
        JAGE_CHECK(dev2 == nullptr || held2);
        if (held2) {
            r::TextureDesc td2 = td;
            td2.name = "mem-16m-dev2";
            const r::TextureHandle big2 = dev2->create_texture(td2);
            JAGE_CHECK(big2.valid());
            const jage::core::MemoryReport both_report = jage::core::memory_report();
            const jage::core::MemoryTotals both_totals = jage::core::memory_totals();
            const std::uint64_t a1 = dev->allocated_bytes();
            const std::uint64_t a2 = dev2->allocated_bytes();
            std::uint64_t row1 = 0, row2 = 0;
            for (const jage::core::MemoryRow& row : both_report.rows) {
                if (row.kind != jage::core::MemoryKind::Device || row.deferred) continue;
                if (row.name == "mem-16m") row1 += row.bytes;
                if (row.name == "mem-16m-dev2") row2 += row.bytes;
            }
            JAGE_CHECK(row1 >= k16MiB && row2 >= k16MiB);
            const bool shared_counter = dev->capabilities().backend == r::Backend::Metal;
            if (shared_counter) {
                JAGE_CHECK(both_report.device_allocated < a1 + a2 - k16MiB);
                JAGE_CHECK(both_totals.device_allocated < a1 + a2 - k16MiB);
                JAGE_CHECK(both_report.device_source.find(", ") == std::string::npos);
            } else {
                JAGE_CHECK(both_report.device_allocated >= a1 + a2);
            }
            dev2->wait_idle();
            dev2->destroy(big2);
        }
    }

    if (dev->capabilities().transient_attachments) {
        const std::uint64_t before_t = dev->allocated_bytes();
        r::TextureDesc tr;
        tr.width = 2048;
        tr.height = 2048;
        tr.format = r::Format::RGBA8Unorm;
        tr.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Transient;
        tr.name = "mem-16m-transient";
        const r::TextureHandle transient = dev->create_texture(tr);
        JAGE_CHECK(transient.valid());
        const std::uint64_t after_t = dev->allocated_bytes();
        std::uint64_t tr_reserved = 0, tr_committed = 0;
        for (const r::MemoryUse& u : dev->memory_by_name())
            if (u.name == "mem-16m-transient" && !u.deferred) { tr_reserved += u.transient_reserved; tr_committed += u.bytes; }
        JAGE_CHECK(tr_reserved >= k16MiB && tr_committed < tr_reserved && after_t - before_t < k16MiB);
        dev->destroy(transient);
    }

    dev->begin_frame();
    JAGE_CHECK(dev->frame_stats().buffers_created == 0);
    r::BufferDesc bd;
    bd.size = 256;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "mem-buf-a";
    const r::BufferHandle b1 = dev->create_buffer(bd);
    bd.name = "mem-buf-b";
    const r::BufferHandle b2 = dev->create_buffer(bd);
    JAGE_CHECK(b1.valid() && b2.valid() && dev->frame_stats().buffers_created == 2);
    dev->end_frame();
    dev->begin_frame();
    JAGE_CHECK(dev->frame_stats().buffers_created == 0);
    dev->end_frame();

    dev->wait_idle();
    dev->destroy(b1);
    dev->destroy(b2);
    dev->destroy(big);
}

JAGE_TEST(reference, memory_report_completes_under_2_ms_on_a_live_device) {
    r::DeviceDesc dd;
    dd.name = "memory-report-cost";
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "memory report cost");
    if (!dev) return;

    r::TextureDesc td;
    td.width = 512;
    td.height = 512;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest;
    td.name = "mem-cost-tex";
    const r::TextureHandle tex = dev->create_texture(td);
    r::BufferDesc bd;
    bd.size = 65536;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "mem-cost-buf";
    const r::BufferHandle buf = dev->create_buffer(bd);
    JAGE_CHECK(tex.valid() && buf.valid());

    // Warm up allocator/device stats once before measuring the steady-state call cost.
    const jage::core::MemoryReport warm = jage::core::memory_report();
    JAGE_CHECK(warm.footprint > 0 && warm.heap_in_use > 0 && warm.device_allocated > 0);

    constexpr std::size_t kCalls = 16;
    jage::test::timing_bound("rhi.reference memory_report on live device", jage::test::Bound::Below, 2.0, "ms (median of 16 calls)", [&] {
        std::vector<double> samples_ms;
        samples_ms.reserve(kCalls);
        for (std::size_t i = 0; i < kCalls; ++i) {
            const std::int64_t t0 = jage::platform::monotonic_ns();
            const jage::core::MemoryReport rep = jage::core::memory_report();
            const std::int64_t t1 = jage::platform::monotonic_ns();
            JAGE_CHECK(rep.footprint > 0 && rep.heap_in_use > 0 && rep.device_allocated > 0);
            samples_ms.push_back(static_cast<double>(t1 - t0) / 1e6);
        }
        std::nth_element(samples_ms.begin(), samples_ms.begin() + static_cast<std::ptrdiff_t>(kCalls / 2), samples_ms.end());
        return samples_ms[kCalls / 2];
    });

    dev->wait_idle();
    dev->destroy(buf);
    dev->destroy(tex);
}

// Sixty-four simultaneous timestamp query pools sub-allocate from shared slabs without hitting the 32-buffer cap,
// recycle cleanly without leaking stale ticks (both unwritten and unsubmitted reused slots resolve 0), and emit zero rhi errors.
JAGE_TEST(reference, sixty_four_live_query_pools_share_slabs_and_recycle_without_stale_readings) {
    struct DiagCap {
        std::vector<std::string> errors;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
        static void sink(const jage::core::Diagnostic& d, void* u) {
            auto* c = static_cast<DiagCap*>(u);
            if (d.severity >= jage::core::Severity::Warning && std::string_view(d.subsystem) == "rhi")
                c->errors.emplace_back(d.message);
            if (c->prev != nullptr) c->prev(d, c->prev_user);
        }
    };
    r::DeviceDesc dd;
    dd.name = "timestamp-slab-suballoc";
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "timestamp query pool slab sub-allocation");
    if (!dev) return;
    {
        r::Device& d = *dev;
        if (!d.capabilities().timestamps) return;
        DiagCap cap;
        cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
        jage::core::set_diagnostic_sink(&DiagCap::sink, &cap);

        constexpr std::size_t kPools = 64;
        constexpr std::uint32_t kSamples = 32;
        std::vector<r::QueryPoolHandle> pools;
        pools.reserve(kPools);
        for (std::size_t i = 0; i < kPools; ++i) pools.push_back(d.create_query_pool(kSamples));

        r::CommandList* cl = d.create_command_list(r::QueueType::Graphics, "slab-ts");
        d.begin_frame();
        cl->begin();
        for (const r::QueryPoolHandle h : pools) {
            if (!h.valid()) continue;
            cl->write_timestamp(h, 0);
            cl->write_timestamp(h, 1);
        }
        cl->end();
        r::CommandList* lists[] = {cl};
        d.submit(r::QueueType::Graphics, lists);
        d.end_frame();
        d.wait_idle();

        std::size_t valid_count = 0;
        std::vector<std::uint64_t> ts(kSamples, 0);
        for (const r::QueryPoolHandle h : pools) {
            if (!h.valid()) continue;
            std::fill(ts.begin(), ts.end(), 0);
            if (d.resolve_timestamps(h, ts) && ts[0] > 0 && ts[1] >= ts[0]) ++valid_count;
        }

        for (const r::QueryPoolHandle h : pools) d.destroy(h);
        pools.clear();
        for (std::uint32_t f = 0; f <= d.frames_in_flight() + 1; ++f) {
            d.begin_frame();
            d.end_frame();
        }
        d.wait_idle();

        for (std::size_t i = 0; i < kPools; ++i) pools.push_back(d.create_query_pool(kSamples));
        bool stale_clean = true;
        for (const r::QueryPoolHandle h : pools) {
            if (!h.valid()) { stale_clean = false; continue; }
            std::fill(ts.begin(), ts.end(), 777u);
            if (d.resolve_timestamps(h, ts)) {
                for (const std::uint64_t v : ts) if (v != 0) stale_clean = false;
            }
        }

        // Exercise the recycle GPU timestamp floor (min_gpu_ts): record a timestamp on a reused slice without submitting it.
        bool unsubmitted_clean = true;
        if (!pools.empty() && pools[0].valid()) {
            r::CommandList* unsub = d.create_command_list(r::QueueType::Graphics, "slab-ts-unsubmitted");
            unsub->begin();
            unsub->write_timestamp(pools[0], 0);
            unsub->end();
            std::fill(ts.begin(), ts.end(), 777u);
            if (d.resolve_timestamps(pools[0], ts) && ts[0] != 0) unsubmitted_clean = false;
            d.destroy_command_list(unsub);
        }

        d.begin_frame();
        cl->begin();
        for (const r::QueryPoolHandle h : pools) {
            if (!h.valid()) continue;
            cl->write_timestamp(h, 0);
            cl->write_timestamp(h, 1);
        }
        cl->end();
        d.submit(r::QueueType::Graphics, lists);
        d.end_frame();
        d.wait_idle();

        std::size_t reused_valid = 0;
        for (const r::QueryPoolHandle h : pools) {
            if (!h.valid()) continue;
            std::fill(ts.begin(), ts.end(), 0);
            if (d.resolve_timestamps(h, ts) && ts[0] > 0 && ts[1] >= ts[0]) ++reused_valid;
        }
        for (const r::QueryPoolHandle h : pools) d.destroy(h);
        d.destroy_command_list(cl);
        d.wait_idle();
        jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
        std::printf("    %s: 64 pools valid=%zu/64 reused=%zu/64 stale_clean=%s unsubmitted_clean=%s rhi_warnings=%zu\n",
                    std::string(r::backend_name(d.capabilities().backend)).c_str(), valid_count, reused_valid, stale_clean ? "yes" : "no",
                    unsubmitted_clean ? "yes" : "no", cap.errors.size());
        JAGE_CHECK(cap.errors.empty());
        JAGE_CHECK(valid_count == kPools);
        JAGE_CHECK(stale_clean);
        JAGE_CHECK(unsubmitted_clean);
        JAGE_CHECK(reused_valid == kPools);
    }
}

JAGE_TEST(reference, validation_reports_an_unset_declared_buffer_on_a_live_device) {
    if (!jage::test::require_native_backend("unset declared buffer validation", suite_desc().backend)) return;
    r::DeviceDesc dd = suite_desc();
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev) return;
    const jage::test::TempDir dir("rhi-unset-buffer");
    const std::string src = p::join(dir.path(), "unset_buffer.slang");
    JAGE_CHECK(p::write_text(src,
        "struct ColorBlock { float4 color; };\n"
        "ConstantBuffer<ColorBlock> gColor;\n"
        "[shader(\"vertex\")] float4 vsMain(uint id : SV_VertexID) : SV_Position { float2 q = float2((id << 1) & 2, id & 2); return float4(q * 2.0 - 1.0, 0.0, 1.0); }\n"
        "[shader(\"fragment\")] float4 fsMain() : SV_Target0 { return gColor.color; }\n"));
    const auto compile = [&](const char* entry, jage::shaders::Stage stage, jage::shaders::CompileResult& out, std::vector<r::ShaderBinding>& bindings) {
        jage::shaders::CompileRequest req;
        req.source_path = src;
        req.search_paths = {dir.path()};
        req.entry = entry;
        req.stage = stage;
        req.target = r::shader_target(*dev);
        out = jage::shaders::compile(req);
        if (!out.ok) return false;
        bindings.clear();
        for (const jage::shaders::Binding& b : out.bindings) {
            r::BindingKind k = r::BindingKind::StorageBuffer;
            if (b.kind == jage::shaders::BindingKind::ConstantBuffer) k = r::BindingKind::ConstantBuffer;
            else if (b.kind == jage::shaders::BindingKind::PushConstant) k = r::BindingKind::PushConstants;
            else if (b.kind == jage::shaders::BindingKind::Texture) k = r::BindingKind::Texture;
            else if (b.kind == jage::shaders::BindingKind::Sampler) k = r::BindingKind::Sampler;
            else if (b.kind == jage::shaders::BindingKind::StorageTexture) k = r::BindingKind::StorageTexture;
            bindings.push_back(r::ShaderBinding{b.name, k, b.set, b.slot, b.size, b.writable, b.texture});
        }
        return true;
    };
    jage::shaders::CompileResult vs_res, fs_res;
    std::vector<r::ShaderBinding> vs_b, fs_b;
    JAGE_CHECK(compile("vsMain", jage::shaders::Stage::Vertex, vs_res, vs_b) && compile("fsMain", jage::shaders::Stage::Fragment, fs_res, fs_b));
    if (!vs_res.ok || !fs_res.ok) return;
    // vertex stage does not read gColor; fragment stage does
    JAGE_CHECK(std::none_of(vs_b.begin(), vs_b.end(), [](const r::ShaderBinding& b) { return b.name == "gColor"; }));
    const auto color_it = std::find_if(fs_b.begin(), fs_b.end(), [](const r::ShaderBinding& b) { return b.name == "gColor"; });
    JAGE_CHECK(color_it != fs_b.end());
    if (color_it == fs_b.end()) return;

    r::ShaderDesc vsd, fsd;
    vsd.stage = r::ShaderStage::Vertex; vsd.code = vs_res.code; vsd.entry = "vsMain"; vsd.bindings = vs_b; vsd.code_hash = vs_res.key; vsd.name = "unset-live-vs";
    fsd.stage = r::ShaderStage::Fragment; fsd.code = fs_res.code; fsd.entry = "fsMain"; fsd.bindings = fs_b; fsd.code_hash = fs_res.key; fsd.name = "unset-live-fs";
    auto vs = dev->create_shader(vsd), fs = dev->create_shader(fsd);
    JAGE_CHECK(vs != nullptr && fs != nullptr);
    if (!vs || !fs) return;
    r::GraphicsPipelineDesc gpd;
    gpd.vertex = vs.get(); gpd.fragment = fs.get(); gpd.raster.cull = r::CullMode::None;
    gpd.color_count = 1; gpd.color_formats[0] = r::Format::RGBA8Unorm; gpd.name = "unset-live-check";
    const r::PipelineHandle pipe = dev->create_graphics_pipeline(gpd);
    r::TextureDesc td;
    td.width = td.height = 4; td.format = r::Format::RGBA8Unorm; td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource; td.name = "unset-live-rt";
    const r::TextureHandle rt = dev->create_texture(td);
    const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    r::BufferDesc bd;
    bd.size = sizeof green; bd.usage = r::BufferUsage::Constant; bd.memory = r::MemoryKind::Upload; bd.name = "unset-live-color";
    const r::BufferHandle cb = dev->create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(green), sizeof green));
    const std::uint32_t pitch = r::texture_copy_pitch(4 * 4);
    r::BufferDesc rd;
    rd.size = static_cast<std::uint64_t>(pitch) * 4; rd.usage = r::BufferUsage::CopyDest; rd.memory = r::MemoryKind::Readback; rd.name = "unset-live-read";
    const r::BufferHandle rb = dev->create_buffer(rd);
    JAGE_CHECK(pipe.valid() && rt.valid() && cb.valid() && rb.valid());

    struct Capture {
        std::string errors;
        static void on(const jage::core::Diagnostic& d, void* u, void*) {
            if (d.severity >= jage::core::Severity::Error && d.subsystem == "rhi") static_cast<Capture*>(u)->errors.append(d.message).append("\n");
        }
    } cap;
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "unset-live");
    r::ResourceState rests = r::ResourceState::Undefined;
    auto run_draw = [&](bool bind_color, std::uint8_t (&pixel)[4]) {
        cap.errors.clear();
        jage::core::set_diagnostic_listener(&Capture::on, &cap, nullptr);
        dev->begin_frame();
        cl->begin();
        const r::TextureBarrier to_rt{rt, rests, r::ResourceState::RenderTarget};
        cl->barrier({&to_rt, 1}, {});
        r::RenderPassDesc rp;
        rp.color_count = 1; rp.colors[0].texture = rt; rp.colors[0].load = r::LoadOp::Clear; rp.colors[0].store = r::StoreOp::Store;
        cl->begin_render_pass(rp);
        cl->set_viewport(r::Viewport{0, 0, 4, 4, 0, 1});
        cl->set_scissor(r::Rect{0, 0, 4, 4});
        cl->set_pipeline(pipe);
        if (bind_color) cl->set_parameter_buffer(r::BindingKind::ConstantBuffer, color_it->slot, cb, 0);
        cl->draw(3, 1, 0, 0);
        cl->end_render_pass();
        const r::TextureBarrier to_src{rt, r::ResourceState::RenderTarget, r::ResourceState::CopySource};
        cl->barrier({&to_src, 1}, {});
        rests = r::ResourceState::CopySource;
        r::TextureRegion reg; reg.width = 4; reg.height = 4;
        cl->copy_texture_to_buffer(rt, reg, rb, 0, pitch);
        cl->end();
        dev->submit(r::QueueType::Graphics, {&cl, 1});
        dev->end_frame();
        dev->wait_idle();
        jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
        std::memcpy(pixel, dev->map(rb), 4);
    };

    std::uint8_t px[4] = {};
    run_draw(false, px);
    JAGE_CHECK(cap.errors.find("unset-live-check") != std::string::npos && cap.errors.find("gColor") != std::string::npos);
    JAGE_CHECK(px[0] == 0 && px[1] == 0 && px[2] == 0);
    run_draw(true, px);
    JAGE_CHECK(cap.errors.empty() && px[0] == 0 && px[1] == 255 && px[2] == 0);

    dev->destroy_command_list(cl);
    dev->destroy(rb);
    dev->destroy(cb);
    dev->destroy(rt);
    dev->destroy(pipe);
}

JAGE_TEST(reference, memory_totals_and_by_name_track_live_and_deferred_resources_on_native_device) {
    namespace core = jage::core;
    r::DeviceDesc dd;
    dd.name = "rhi-memory-totals";
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "memory totals");
    if (!dev) return;

    const auto sum_matches = [&](const r::MemoryTotals& totals) {
        const std::vector<r::MemoryUse> rows = dev->memory_by_name();
        std::uint64_t live_tex = 0, live_buf = 0, def_bytes = 0;
        std::uint32_t tex_count = 0, buf_count = 0;
        for (const r::MemoryUse& u : rows) {
            if (u.deferred) {
                def_bytes += u.bytes;
            } else if (u.kind == r::MemoryUse::Kind::Texture) {
                live_tex += u.bytes;
                tex_count += u.count;
            } else {
                live_buf += u.bytes;
                buf_count += u.count;
            }
        }
        return totals.texture_bytes == live_tex && totals.buffer_bytes == live_buf && totals.deferred_bytes == def_bytes &&
               totals.textures == tex_count && totals.buffers == buf_count;
    };
    const auto find_row = [](const std::vector<r::MemoryUse>& rows, std::string_view name, r::MemoryUse::Kind kind, bool deferred) -> const r::MemoryUse* {
        for (const r::MemoryUse& u : rows)
            if (u.name == name && u.kind == kind && u.deferred == deferred) return &u;
        return nullptr;
    };

    dev->begin_frame();
    dev->end_frame();
    dev->wait_idle();
    const r::MemoryTotals base = dev->memory_totals();
    JAGE_CHECK(!dev->memory_by_name().empty());
    JAGE_CHECK(sum_matches(base));

    r::TextureDesc td;
    td.width = 256;
    td.height = 256;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest;
    td.name = "g4-shared";
    const r::TextureHandle tex = dev->create_texture(td);

    r::BufferDesc bd;
    bd.size = 65536;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "g4-shared";
    const r::BufferHandle buf = dev->create_buffer(bd);
    JAGE_CHECK(tex.valid() && buf.valid());
    dev->wait_idle();

    const std::vector<r::MemoryUse> live_rows = dev->memory_by_name();
    const r::MemoryUse* tex_row = find_row(live_rows, "g4-shared", r::MemoryUse::Kind::Texture, false);
    const r::MemoryUse* buf_row = find_row(live_rows, "g4-shared", r::MemoryUse::Kind::Buffer, false);
    JAGE_CHECK(tex_row != nullptr && tex_row->bytes >= 256u * 256u * 4u && tex_row->count == 1);
    JAGE_CHECK(buf_row != nullptr && buf_row->bytes >= 65536u && buf_row->count == 1);
    const std::uint64_t tex_bytes = tex_row != nullptr ? tex_row->bytes : 0;
    const std::uint64_t buf_bytes = buf_row != nullptr ? buf_row->bytes : 0;

    const r::MemoryTotals live = dev->memory_totals();
    JAGE_CHECK(live.textures == base.textures + 1 && live.texture_bytes == base.texture_bytes + tex_bytes);
    JAGE_CHECK(live.buffers == base.buffers + 1 && live.buffer_bytes == base.buffer_bytes + buf_bytes);
    JAGE_CHECK(sum_matches(live));

    if (dev->capabilities().transient_attachments) {
        r::TextureDesc tr;
        tr.width = 256;
        tr.height = 256;
        tr.format = r::Format::RGBA8Unorm;
        tr.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Transient;
        tr.name = "g4-transient";
        const r::TextureHandle transient = dev->create_texture(tr);
        JAGE_CHECK(transient.valid());
        JAGE_CHECK(sum_matches(dev->memory_totals()));
        dev->destroy(transient);
        for (std::uint32_t i = 0; i <= dev->frames_in_flight() + 1; ++i) { dev->begin_frame(); dev->end_frame(); }
        dev->wait_idle();
        dev->begin_frame();
        dev->end_frame();
        dev->wait_idle();
    }

    core::ProfilerConsumer consumer;
    core::reset();
    dev->begin_frame();
    dev->destroy(tex);

    const r::MemoryTotals deferred = dev->memory_totals();
    JAGE_CHECK(deferred.textures == base.textures && deferred.texture_bytes == base.texture_bytes);
    JAGE_CHECK(deferred.deferred_bytes == base.deferred_bytes + tex_bytes);
    JAGE_CHECK(sum_matches(deferred));
    const std::vector<r::MemoryUse> def_rows = dev->memory_by_name();
    const r::MemoryUse* def_tex = find_row(def_rows, "g4-shared", r::MemoryUse::Kind::Texture, true);
    JAGE_CHECK(def_tex != nullptr && def_tex->bytes == tex_bytes && def_tex->count == 1);

    dev->end_frame();
    JAGE_CHECK(core::latest_value("rhi.texture_bytes", true) == static_cast<std::int64_t>(deferred.texture_bytes));
    JAGE_CHECK(core::latest_value("rhi.buffer_bytes", true) == static_cast<std::int64_t>(deferred.buffer_bytes));
    JAGE_CHECK(core::latest_value("rhi.deferred_bytes", true) == static_cast<std::int64_t>(deferred.deferred_bytes));

    for (std::uint32_t i = 0; i <= dev->frames_in_flight() + 1; ++i) {
        dev->begin_frame();
        dev->end_frame();
    }
    dev->wait_idle();
    dev->begin_frame();
    dev->end_frame();
    dev->wait_idle();

    const r::MemoryTotals retired = dev->memory_totals();
    JAGE_CHECK(retired.deferred_bytes == base.deferred_bytes);
    JAGE_CHECK(sum_matches(retired));
    const std::vector<r::MemoryUse> retired_rows = dev->memory_by_name();
    JAGE_CHECK(find_row(retired_rows, "g4-shared", r::MemoryUse::Kind::Texture, false) == nullptr);
    JAGE_CHECK(find_row(retired_rows, "g4-shared", r::MemoryUse::Kind::Texture, true) == nullptr);
    JAGE_CHECK(core::latest_value("rhi.deferred_bytes", true) == static_cast<std::int64_t>(retired.deferred_bytes));

    dev->destroy(buf);
    for (std::uint32_t i = 0; i <= dev->frames_in_flight() + 1; ++i) { dev->begin_frame(); dev->end_frame(); }
    dev->wait_idle();

    jage::platform::ProcessResult cli_res;
    const std::string_view cli_args[] = {"rhi-info", "--backend", "null", "--memory", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli_args, cli_res));
    JAGE_CHECK(cli_res.stdout_text.find("\"computed\": true") != std::string::npos);
    JAGE_CHECK(cli_res.stdout_text.find("\"async_copy\": false") != std::string::npos);
    JAGE_CHECK(cli_res.stdout_text.find("\"copy_queue_family\": -1") != std::string::npos);
    JAGE_CHECK(cli_res.stdout_text.find("\"texture_bytes\": 4") != std::string::npos);
    JAGE_CHECK(cli_res.stdout_text.find("\"bindless-white\"") != std::string::npos);
}

JAGE_TEST(reference, a_native_frame_records_rhi_zones_and_counters) {
    namespace core = jage::core;
    r::DeviceDesc dd;
    dd.name = "rhi-profiler-zones";
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "profiler zones");
    if (!dev) return;

    r::TextureDesc td;
    td.width = 16;
    td.height = 16;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::RenderTarget;
    td.name = "g5-native-rt";
    const r::TextureHandle rt = dev->create_texture(td);
    r::BufferDesc bd;
    bd.size = 256;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "g5-native-buf";
    const r::BufferHandle buf = dev->create_buffer(bd);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "g5-native-list");
    JAGE_CHECK(rt.valid() && buf.valid() && cl != nullptr);

    const bool prev_always = core::profiler_always();
    core::set_profiler_always(false);
    {
        core::ProfilerConsumer consumer;
        core::reset();
        dev->begin_frame();
        cl->begin();
        const r::TextureBarrier to_rt{rt, r::ResourceState::Common, r::ResourceState::RenderTarget};
        cl->barrier({&to_rt, 1}, {});
        r::RenderPassDesc rp;
        rp.color_count = 1;
        rp.colors[0].texture = rt;
        rp.colors[0].load = r::LoadOp::Clear;
        rp.colors[0].store = r::StoreOp::Store;
        cl->begin_render_pass(rp);
        cl->end_render_pass();
        cl->end();
        const std::uint64_t fence = dev->submit(r::QueueType::Graphics, {&cl, 1});
        dev->wait(r::QueueType::Graphics, fence);
        dev->end_frame();

        const r::MemoryTotals totals = dev->memory_totals();
        const core::Capture cap = core::capture();
        const auto has_zone = [&](std::string_view name) {
            for (const core::Zone& z : cap.zones)
                if (z.subsystem == "rhi" && z.name == name) return true;
            return false;
        };
        const auto has_counter = [&](std::string_view name, std::int64_t& out) {
            for (const core::CounterSample& s : cap.counters) {
                if (s.subsystem == "rhi" && s.name == name) { out = s.value; return true; }
            }
            return false;
        };
        JAGE_CHECK(has_zone("begin_frame") && has_zone("submit") && has_zone("wait"));
        std::int64_t v = -1;
        JAGE_CHECK(has_counter("rhi.command_lists", v) && v == 1);
        JAGE_CHECK(has_counter("rhi.draws", v) && v == 0);
        JAGE_CHECK(has_counter("rhi.dispatches", v) && v == 0);
        JAGE_CHECK(has_counter("rhi.pipeline_misses", v) && v == 0);
        JAGE_CHECK(has_counter("rhi.texture_bytes", v) && v == static_cast<std::int64_t>(totals.texture_bytes) && v > 0);
        JAGE_CHECK(has_counter("rhi.buffer_bytes", v) && v == static_cast<std::int64_t>(totals.buffer_bytes) && v > 0);
    }
    core::set_profiler_always(prev_always);

    dev->wait_idle();
    dev->destroy_command_list(cl);
    dev->destroy(buf);
    dev->destroy(rt);
}

JAGE_TEST(reference, a_trivial_render_pass_after_a_heavy_pass_excludes_inter_stage_wait_on_metal) {
    r::DeviceDesc dd;
    dd.name = "metal-pass-timing";
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "Metal pass timestamp wait exclusion");
    if (!dev) return;
    if (dev->capabilities().backend != r::Backend::Metal || !dev->capabilities().timestamps) return;

    const std::string src = R"(
struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
[shader("vertex")]
VsOut vsTri(uint vid : SV_VertexID) {
    float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };
    VsOut o;
    o.pos = float4(p[vid], 0, 1);
    o.uv = p[vid] * 0.5 + 0.5;
    return o;
}
[shader("fragment")]
float4 fsHeavy(VsOut i) : SV_Target {
    float4 acc = float4(i.uv.x, i.uv.y, 0.25, 1.0);
    for (uint k = 0; k < 2048; ++k) {
        acc = sin(acc * 1.37 + float4(0.11, 0.23, 0.37, 0.53)) * 0.5 + 0.5;
    }
    return acc;
}
[shader("fragment")]
float4 fsLut(VsOut i) : SV_Target {
    return float4(i.uv.x, i.uv.y, 0.5, 1.0);
}
)";
    const jage::shaders::Target target = r::shader_target(*dev);
    const jage::test::TempDir tmp("metal-pass-ts");
    const std::string& dir = tmp.path();
    const std::string path = jage::platform::join(dir, "passes.slang");
    JAGE_CHECK(jage::platform::write_text(path, src));
    const auto compile = [&](const char* entry, jage::shaders::Stage stage) {
        jage::shaders::CompileRequest req;
        req.source_path = path;
        req.search_paths = {dir};
        req.entry = entry;
        req.stage = stage;
        req.target = target;
        return jage::shaders::compile(req);
    };
    const auto vs_res = compile("vsTri", jage::shaders::Stage::Vertex);
    const auto heavy_res = compile("fsHeavy", jage::shaders::Stage::Fragment);
    const auto lut_res = compile("fsLut", jage::shaders::Stage::Fragment);
    JAGE_CHECK(vs_res.ok && heavy_res.ok && lut_res.ok);
    if (!vs_res.ok || !heavy_res.ok || !lut_res.ok) return;

    auto to_rhi = [&](const jage::shaders::CompileResult& cr, const char* entry, r::ShaderStage st, const char* name) {
        std::vector<r::ShaderBinding> bindings;
        for (const jage::shaders::Binding& b : cr.bindings) {
            const r::BindingKind kind = b.kind == jage::shaders::BindingKind::Texture ? r::BindingKind::Texture : r::BindingKind::ConstantBuffer;
            bindings.push_back(r::ShaderBinding{b.name, kind, b.set, b.slot, b.size, b.writable});
        }
        r::ShaderDesc sd;
        sd.stage = st; sd.code = cr.code; sd.code_hash = cr.key; sd.entry = entry; sd.bindings = bindings; sd.name = name;
        return dev->create_shader(sd);
    };
    auto vs = to_rhi(vs_res, "vsTri", r::ShaderStage::Vertex, "ts-vs");
    auto fs_heavy = to_rhi(heavy_res, "fsHeavy", r::ShaderStage::Fragment, "ts-heavy-fs");
    auto fs_lut = to_rhi(lut_res, "fsLut", r::ShaderStage::Fragment, "ts-lut-fs");

    r::GraphicsPipelineDesc gpd;
    gpd.vertex = vs.get();
    gpd.fragment = fs_heavy.get();
    gpd.color_count = 1;
    gpd.color_formats[0] = r::Format::RGBA8Unorm;
    gpd.name = "ts-heavy-pipe";
    const r::PipelineHandle heavy_pipe = dev->create_graphics_pipeline(gpd);
    gpd.fragment = fs_lut.get();
    gpd.name = "ts-lut-pipe";
    const r::PipelineHandle lut_pipe = dev->create_graphics_pipeline(gpd);

    r::TextureDesc td;
    td.width = 512; td.height = 512; td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    td.name = "ts-heavy-rt";
    const r::TextureHandle heavy_rt = dev->create_texture(td);
    td.width = 1024; td.height = 32;
    td.name = "ts-lut-rt";
    const r::TextureHandle lut_rt = dev->create_texture(td);
    const r::QueryPoolHandle pool = dev->create_query_pool(8);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "ts-passes");
    JAGE_CHECK(heavy_pipe.valid() && lut_pipe.valid() && heavy_rt.valid() && lut_rt.valid() && pool.valid() && cl != nullptr);

    bool resolved_any = false;
    r::ResourceState heavy_state = r::ResourceState::Common;
    r::ResourceState lut_state = r::ResourceState::Common;
    const auto measure = [&]() -> jage::test::TimingMeasure {
        double best_heavy_ms = 0.0, min_lut_ms = 1e9, min_frag_ms = 1e9, min_vert_ms = 1e9;
        bool round_resolved = false;
        for (int f = 0; f < 5; ++f) {
            dev->begin_frame();
            cl->begin();
            const r::TextureBarrier to_rt[] = {
                {heavy_rt, heavy_state, r::ResourceState::RenderTarget},
                {lut_rt, lut_state, r::ResourceState::RenderTarget},
            };
            cl->barrier(to_rt, {});
            heavy_state = lut_state = r::ResourceState::RenderTarget;
        r::RenderPassDesc rp;
        rp.name = "heavy";
        rp.color_count = 1;
        rp.colors[0].texture = heavy_rt;
        rp.colors[0].load = r::LoadOp::Clear;
        rp.colors[0].store = r::StoreOp::Store;
        rp.timestamps = pool;
        rp.timestamp_begin = 0;
        rp.timestamp_end = 1;
        cl->begin_render_pass(rp);
        cl->set_pipeline(heavy_pipe);
        cl->set_viewport(r::Viewport{0, 0, 512, 512, 0, 1});
        cl->set_scissor(r::Rect{0, 0, 512, 512});
        cl->draw(3, 1, 0, 0);
        cl->end_render_pass();


        // Trivial 1024x32 LUT pass after heavy: paired TBDR timing drops the wait for heavy's fragment stage.
        r::RenderPassDesc lut_rp;
        lut_rp.name = "lut-own";
        lut_rp.color_count = 1;
        lut_rp.colors[0].texture = lut_rt;
        lut_rp.colors[0].load = r::LoadOp::Clear;
        lut_rp.colors[0].store = r::StoreOp::Store;
        lut_rp.timestamps = pool;
        lut_rp.timestamp_begin = 2;
        lut_rp.timestamp_end = 3;
        cl->begin_render_pass(lut_rp);
        cl->set_pipeline(lut_pipe);
        cl->set_viewport(r::Viewport{0, 0, 1024, 32, 0, 1});
        cl->set_scissor(r::Rect{0, 0, 1024, 32});
        cl->draw(3, 1, 0, 0);
        cl->end_render_pass();

        // Explicit stage split: fragment span in [4, 5] and vertex span in [6, 7].
        r::RenderPassDesc split_rp = lut_rp;
        split_rp.name = "lut-split";
        split_rp.timestamp_begin = 4;
        split_rp.timestamp_end = 5;
        split_rp.vertex_timestamp_begin = 6;
        split_rp.vertex_timestamp_end = 7;
        cl->begin_render_pass(split_rp);
        cl->set_pipeline(lut_pipe);
        cl->set_viewport(r::Viewport{0, 0, 1024, 32, 0, 1});
        cl->set_scissor(r::Rect{0, 0, 1024, 32});
        cl->draw(3, 1, 0, 0);
        cl->end_render_pass();

        cl->end();
        dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, {&cl, 1}));
        dev->end_frame();

        std::uint64_t ns[8] = {};
        if (f >= 1 && dev->resolve_timestamps(pool, ns) && ns[1] > ns[0] && ns[3] > ns[2] && ns[5] > ns[4] && ns[7] > ns[6]) {
            round_resolved = true;
            resolved_any = true;
            best_heavy_ms = std::max(best_heavy_ms, static_cast<double>(ns[1] - ns[0]) / 1e6);
            min_lut_ms = std::min(min_lut_ms, static_cast<double>(ns[3] - ns[2]) / 1e6);
            min_frag_ms = std::min(min_frag_ms, static_cast<double>(ns[5] - ns[4]) / 1e6);
            min_vert_ms = std::min(min_vert_ms, static_cast<double>(ns[7] - ns[6]) / 1e6);
        }
        }
        char buf[192];
        std::snprintf(buf, sizeof(buf), "heavy=%.3f ms lut=%.3f ms split(frag=%.3f ms vert=%.3f ms)", best_heavy_ms, min_lut_ms, min_frag_ms, min_vert_ms);
        const bool held = round_resolved && best_heavy_ms >= 0.5 && min_lut_ms < 0.2 && min_frag_ms < 0.2 && min_vert_ms < 0.2;
        return {held, buf};
    };
    const bool timing_ok = jage::test::timing_holds("rhi.reference Metal pass wait exclusion",
                                                    "heavy >= 0.5 ms, lut < 0.2 ms, split frag & vert < 0.2 ms",
                                                    measure);
    JAGE_CHECK(resolved_any);
    JAGE_CHECK(timing_ok);

    dev->wait_idle();
    dev->destroy_command_list(cl);
    dev->destroy(pool);
    dev->destroy(lut_rt);
    dev->destroy(heavy_rt);
    dev->destroy(lut_pipe);
    dev->destroy(heavy_pipe);
}
