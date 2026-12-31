// rhi.reference_webgpu: the reference cases on the WebGPU device in a browser page, driven by its own frame callback (manual 08, "WebGPU device").
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <emscripten/emscripten.h>
#include <emscripten/eventloop.h>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/webgpu.hpp"
#include "../../../player/src/capture_readback.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/test.hpp"

namespace r = jage::rhi;
namespace p = jage::platform;

namespace {

struct Run {
    std::unique_ptr<r::Device> device;
    std::size_t next = 0;
    bool waiting = false;
    r::ReferenceRun run;
    r::BufferHandle capture_buffer;
    jage::player::detail::CaptureReadback capture;
    int failures = 0, passed = 0, steps = 0;
};
Run g;

void finish(int code) {
    std::printf("reference_webgpu: %d passed, %d failed\n", g.passed, g.failures);
    if (code != 0) {
        // the requests a cache-only build missed: the host compiles them with jage shader-precompile (manual 08, "WebGPU device")
        std::vector<std::uint8_t> missing;
        if (p::read_file(jage::shaders::missing_requests_file(), missing) && !missing.empty()) std::printf("jage-missing-begin\n%.*s\njage-missing-end\n", static_cast<int>(missing.size()), reinterpret_cast<const char*>(missing.data()));
    }
    g.device.reset();
    std::printf("jage-exit %d\n", code);
    std::fflush(stdout);
    emscripten_force_exit(code);
}

void attachment_and_copies(r::Device& dev) {
    r::CommandList* list = dev.create_command_list(r::QueueType::Graphics, "web-formats");
    list->begin();
    r::TextureHandle depth;
    if (dev.supports_format(r::Format::D32FloatS8, r::TextureUsage::DepthStencil)) {
        r::TextureDesc td;
        td.format = r::Format::D32FloatS8;
        td.usage = r::TextureUsage::DepthStencil;
        depth = dev.create_texture(td);
        r::RenderPassDesc pass;
        pass.depth.texture = depth;
        pass.depth.clear_stencil = 7;
        list->begin_render_pass(pass);
        list->end_render_pass();
        if (!depth.valid()) ++g.failures;
    }
    r::BufferDesc bd;
    bd.size = 256;
    bd.usage = r::BufferUsage::CopySource;
    bd.memory = r::MemoryKind::Upload;
    const auto bytes = dev.create_buffer(bd);
    std::vector<r::TextureHandle> textures;
    for (const auto format : {r::Format::BC1Srgb, r::Format::ASTC5x5Unorm, r::Format::ASTC6x6Unorm}) {
        r::TextureDesc td;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
        if (!dev.supports_format(format, td.usage)) continue;
        td.format = format;
        td.width = td.height = r::format_block_width(format);
        td.mips = 2;
        const auto src = dev.create_texture(td), dst = dev.create_texture(td);
        textures.push_back(src);
        textures.push_back(dst);
        r::TextureRegion small;
        small.mip = 1;
        list->copy_buffer_to_texture(bytes, 0, 256, src, small);
        list->copy_texture(src, small, dst, small);
        if (!src.valid() || !dst.valid()) ++g.failures;
    }
    list->end();
    r::CommandList* lists[] = {list};
    (void)dev.submit(r::QueueType::Graphics, lists);
    dev.destroy_command_list(list);
    for (const auto h : textures) dev.destroy(h);
    if (depth.valid()) dev.destroy(depth);
    dev.destroy(bytes);
}

void start_capture(r::Device& dev) {
    const std::uint8_t pixels[] = {0, 0, 0, 255, 17, 83, 169, 255};
    r::BufferDesc bd;
    bd.size = sizeof pixels;
    bd.usage = r::BufferUsage::CopySource;
    bd.memory = r::MemoryKind::Upload;
    const auto src = dev.create_buffer(bd, pixels);
    bd.size = r::texture_copy_pitch(4);
    bd.usage = r::BufferUsage::CopyDest;
    bd.memory = r::MemoryKind::Readback;
    g.capture_buffer = dev.create_buffer(bd);
    r::TextureDesc td;
    td.type = r::TextureType::Texture3D;
    td.depth = 2;
    td.usage = r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
    const auto image = dev.create_texture(td);
    auto* list = dev.create_command_list(r::QueueType::Graphics, "page-capture");
    list->begin();
    r::TextureRegion both;
    both.depth = 2;
    list->copy_buffer_to_texture(src, 0, 4, image, both);
    r::TextureRegion second;
    second.z = 1;
    list->copy_texture_to_buffer(image, second, g.capture_buffer, 0, r::texture_copy_pitch(4));
    list->end();
    r::CommandList* lists[] = {list};
    (void)dev.submit(r::QueueType::Graphics, lists);
    g.capture.read.ask(dev, g.capture_buffer);
    if (!g.capture_buffer.valid() || !g.capture.read.ticket.valid()) ++g.failures;
    dev.destroy_command_list(list);
    dev.destroy(src);
    dev.destroy(image);
}

void compare(const r::ReferenceCase& c, const std::vector<std::uint8_t>& out) {
    const std::string file = p::join("/jage/ref", std::string(c.name) + (c.compute ? ".bin" : ".rgba"));
    std::vector<std::uint8_t> ref;
    if (!jage::test::read_reference(file, ref)) { ++g.failures; return; }
    // within one level, but for the software adapter's triangle tips: at most 0.25 % of the pixels farther (tools/ci/check_references.py)
    std::size_t far = 0;
    const bool sized = out.size() == ref.size();
    for (std::size_t i = 0; sized && i + 4 <= out.size(); i += 4) {
        bool off = false;
        for (std::size_t k = 0; k < 4; ++k) off = off || (out[i + k] > ref[i + k] ? out[i + k] - ref[i + k] : ref[i + k] - out[i + k]) > 1;
        if (off) ++far;
    }
    const std::size_t allowed = c.compute ? 0 : out.size() / 4 / 400;
    if (!sized || far > allowed) {
        std::printf("    %s: %zu pixels off by more than one level, %zu allowed (%s)\n", std::string(c.name).c_str(), far, allowed, sized ? r::describe_difference(out, ref, c.width).c_str() : "sizes differ");
        ++g.failures;
        return;
    }
    std::printf("    %s: matches, %zu pixels at the tips\n", std::string(c.name).c_str(), far);
    ++g.passed;
}

// Eight colour targets within the 32 bytes a sample WebGPU guarantees make a pipeline, eight RGBA16F (64 bytes) are refused with the count.
void targets() {
    std::vector<std::uint8_t> code;
    jage::shaders::CompileRequest req;
    req.source_path = p::join(p::join(jage::shaders::engine_library_path(), "rhi"), "flat.slang");
    req.search_paths.push_back(p::join(jage::shaders::engine_library_path(), "rhi"));
    req.target = jage::shaders::Target::Wgsl;
    req.site = "reference_webgpu.cpp:targets";
    const auto shader = [&](std::string_view entry, jage::shaders::Stage stage, r::ShaderStage rs, jage::shaders::CompileResult& result) -> std::unique_ptr<r::ShaderObject> {
        req.entry = std::string(entry);
        req.stage = stage;
        result = jage::shaders::compile(req);
        if (!result.ok) { std::printf("    targets: %s\n", result.diagnostics.c_str()); return nullptr; }
        r::ShaderDesc sd;
        sd.stage = rs;
        sd.code = result.code;
        sd.entry = entry;
        sd.code_hash = result.key;
        return g.device->create_shader(sd);
    };
    jage::shaders::CompileResult vr, fr;
    const std::unique_ptr<r::ShaderObject> vs = shader("vsMain", jage::shaders::Stage::Vertex, r::ShaderStage::Vertex, vr);
    const std::unique_ptr<r::ShaderObject> fs = shader("fsMain", jage::shaders::Stage::Fragment, r::ShaderStage::Fragment, fr);
    if (vs == nullptr || fs == nullptr) { ++g.failures; return; }
    static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
    static const r::VertexBufferLayout layouts[] = {{12, false}};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.fragment = fs.get();
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.color_count = 8;
    for (std::uint32_t i = 0; i < 8; ++i) { pd.color_formats[i] = r::Format::RGBA8Unorm; pd.blend[i].write_mask = i == 0 ? 0xF : 0; }
    pd.name = "eight-rgba8";
    const r::PipelineHandle fits = g.device->create_graphics_pipeline(pd);
    for (std::uint32_t i = 0; i < 8; ++i) pd.color_formats[i] = r::Format::RGBA16Float;
    pd.name = "eight-rgba16f";
    const r::PipelineHandle over = g.device->create_graphics_pipeline(pd);
    const bool ok = fits.valid() && !over.valid();
    std::printf("    targets: eight RGBA8 %s, eight RGBA16F %s\n", fits.valid() ? "made" : "refused", over.valid() ? "made" : "refused");
    if (fits.valid()) g.device->destroy(fits);
    if (ok) ++g.passed;
    else ++g.failures;
    g.device->poll_completions();
}

// The rhi errors emitted while it lives, one per line.
struct RhiErrors {
    std::string text;
    RhiErrors() { jage::core::set_diagnostic_listener(&listen, this, nullptr); }
    ~RhiErrors() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    RhiErrors(const RhiErrors&) = delete;
    RhiErrors& operator=(const RhiErrors&) = delete;
    static void listen(const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity >= jage::core::Severity::Error && d.subsystem == "rhi") static_cast<RhiErrors*>(user)->text.append(d.message).append("\n");
    }
    [[nodiscard]] bool has(std::string_view part) const { return text.find(part) != std::string::npos; }
    [[nodiscard]] std::size_t lines() const { return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')); }
};

// A draw whose pass reads or window want more 2D units than the pipeline has is refused with one error naming the pipeline, the type and both
// counts; a declared cube texture, a type the pipeline has no units of, counts for nothing.
void units() {
    r::Device& dev = *g.device;
    jage::shaders::CompileRequest req;
    req.source_path = p::join(p::join(jage::shaders::engine_library_path(), "rhi"), "textured.slang");
    req.search_paths.push_back(p::join(jage::shaders::engine_library_path(), "rhi"));
    req.target = jage::shaders::Target::Wgsl;
    req.site = "reference_webgpu.cpp:units";
    const auto shader = [&](std::string_view entry, jage::shaders::Stage stage, r::ShaderStage rs, jage::shaders::CompileResult& result) -> std::unique_ptr<r::ShaderObject> {
        req.entry = std::string(entry);
        req.stage = stage;
        result = jage::shaders::compile(req);
        if (!result.ok) { std::printf("    units: %s\n", result.diagnostics.c_str()); return nullptr; }
        r::ShaderDesc sd;
        sd.stage = rs;
        sd.code = result.code;
        sd.entry = entry;
        sd.code_hash = result.key;
        return dev.create_shader(sd);
    };
    jage::shaders::CompileResult vr, fr;
    const std::unique_ptr<r::ShaderObject> vs = shader("vsMain", jage::shaders::Stage::Vertex, r::ShaderStage::Vertex, vr);
    const std::unique_ptr<r::ShaderObject> fs = shader("fsMain", jage::shaders::Stage::Fragment, r::ShaderStage::Fragment, fr);
    if (vs == nullptr || fs == nullptr) { ++g.failures; return; }
    static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float2, 12, 0, "TEXCOORD", 0}};
    static const r::VertexBufferLayout layouts[] = {{20, false}};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.fragment = fs.get();
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.raster.cull = r::CullMode::None;
    pd.topology = r::PrimitiveTopology::TriangleStrip;
    pd.name = "units-textured";
    const r::PipelineHandle pipe = dev.create_graphics_pipeline(pd);
    std::uint32_t materials_slot = 0;
    for (const jage::shaders::Binding& b : fr.bindings) if (b.name == "gMaterials") materials_slot = b.slot;
    const std::uint8_t grey[4] = {128, 128, 128, 255};
    const auto texture = [&](r::TextureType type, r::BindlessResidency residency, std::string_view name) {
        r::TextureDesc td;
        td.type = type;
        td.layers = type == r::TextureType::TextureCube ? 6 : 1;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
        td.residency = residency;
        td.name = name;
        std::vector<std::uint8_t> px;
        for (std::uint32_t i = 0; i < td.layers; ++i) px.insert(px.end(), grey, grey + 4);
        return dev.create_texture(td, px);
    };
    std::vector<r::TextureHandle> reads;
    for (int i = 0; i < 14; ++i) reads.push_back(texture(r::TextureType::Texture2D, r::BindlessResidency::Global, "units-read"));
    const r::TextureHandle cube = texture(r::TextureType::TextureCube, r::BindlessResidency::Global, "units-cube");
    const r::TextureHandle material = texture(r::TextureType::Texture2D, r::BindlessResidency::Window, "units-material");
    const r::Capabilities& caps = dev.capabilities();
    std::uint32_t material_index = dev.bindless_index(material);
    if (r::bindless_window(material_index, caps) != 1) material_index = dev.bindless_alias(material_index, 1);
    struct Material { std::uint32_t texture, sampler; float pad[2]; float tint[4]; };
    const Material mats[1] = {{material_index, 0, {0, 0}, {1, 1, 1, 1}}};
    r::BufferDesc mb;
    mb.size = sizeof mats;
    mb.usage = r::BufferUsage::Storage;
    mb.memory = r::MemoryKind::Upload;
    mb.name = "units-materials";
    const r::BufferHandle materials = dev.create_buffer(mb, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(mats), sizeof mats));
    const float verts[] = {-1, -1, 0.5f, 0, 1, 1, -1, 0.5f, 1, 1, -1, 1, 0.5f, 0, 0, 1, 1, 0.5f, 1, 0};
    r::BufferDesc vd;
    vd.size = sizeof verts;
    vd.usage = r::BufferUsage::Vertex;
    vd.memory = r::MemoryKind::Upload;
    vd.name = "units-vertices";
    const r::BufferHandle vb = dev.create_buffer(vd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(verts), sizeof verts));
    r::TextureDesc cd;
    cd.width = cd.height = 4;
    cd.usage = r::TextureUsage::RenderTarget;
    cd.name = "units-target";
    const r::TextureHandle target = dev.create_texture(cd);
    const auto draw = [&](r::PipelineHandle pipeline, std::size_t declared, std::string_view want, bool named = false, bool repeated = false) {
        const std::uint64_t skipped = r::webgpu::stats(dev).draws_skipped;
        RhiErrors errors;
        r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "units");
        cl->begin();
        std::vector<r::TextureHandle> uses(reads.begin(), reads.begin() + static_cast<std::ptrdiff_t>(declared));
        uses.push_back(cube);
        r::RenderPassDesc rp;
        rp.name = "units-pass";
        rp.color_count = 1;
        rp.colors[0].texture = target;
        cl->begin_render_pass(rp);
        cl->use_resources(uses, {});
        if (named) r::webgpu::named_pass_textures(*cl, std::span<const r::TextureHandle>(reads.data(), 6));
        cl->set_pipeline(pipeline);
        cl->set_viewport(r::Viewport{0, 0, 4, 4, 0, 1});
        cl->set_scissor(r::Rect{0, 0, 4, 4});
        cl->set_vertex_buffer(0, vb, 0);
        cl->set_parameter_buffer(r::BindingKind::StorageBuffer, materials_slot, materials, 0);
        cl->set_bindless_window(1, 0);
        const std::uint32_t push[4] = {0, 0, 0, 0};
        cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
        cl->draw(4, 1, 0, 0);
        cl->end_render_pass();
        cl->end();
        r::CommandList* lists[] = {cl};
        const std::uint64_t value = dev.submit(r::QueueType::Graphics, lists);
        dev.destroy_command_list(cl);
        if (value == 0 || dev.submitted_value(r::QueueType::Graphics) != value || dev.submitted_value(r::QueueType::Count) != 0) return false;
        const std::uint64_t refused = r::webgpu::stats(dev).draws_skipped - skipped;
        const bool ok = want.empty() ? errors.text.empty() && refused == (repeated ? 1u : 0u) : errors.has(want) && errors.lines() == 1 && refused == 1;
        std::printf("    units: %zu declared 2D reads and the window: %s%s", declared, ok ? "as expected" : "unexpected", errors.text.empty() ? "\n" : (", " + errors.text).c_str());
        return ok;
    };
    const auto other = dev.create_graphics_pipeline(pd);
    const bool ok = pipe.valid() && other.valid() && draw(pipe, 14, "", true) &&
                    draw(pipe, 14, "WebGPU: a draw with the pipeline units-textured in the pass units-pass: 14 2D textures declared with use_resources, the pipeline has 13 2D units") &&
                    draw(pipe, 14, "", false, true) &&
                    draw(other, 13, "WebGPU: a draw with the pipeline units-textured in the pass units-pass: the texture units-material (window 1, entry 0) has no 2D unit: 14 2D textures for the pass and its window, the pipeline has 13 2D units") &&
                    draw(pipe, 12, "");
    const std::uint32_t twin = dev.bindless_alias_again(dev.bindless_index(material), 1);
    const bool distinct = material_index != r::kInvalidBindless && twin != r::kInvalidBindless && twin != material_index && r::bindless_window(twin, caps) == 1;
    std::printf("    sampler aliases in window 1: %u and %u\n", material_index, twin);
    if (distinct) ++g.passed;
    else ++g.failures;
    if (other.valid()) dev.destroy(other);
    if (ok) ++g.passed;
    else ++g.failures;
    for (const r::TextureHandle h : reads) dev.destroy(h);
    dev.destroy(cube);
    dev.destroy(material);
    dev.destroy(target);
    dev.destroy(vb);
    dev.destroy(materials);
    if (pipe.valid()) dev.destroy(pipe);
    dev.poll_completions();
}

// A plain 2D texture where the shader reads an array is one error with the pipeline, the slot and both kinds, its dispatches are skipped; an array runs.
void texture_kinds() {
    r::Device& dev = *g.device;
    static constexpr std::string_view kCode = "@binding(3) @group(0) var gArray : texture_2d_array<f32>;\n@binding(4) @group(0) var<storage, read_write> gOut : array<f32>;\n"
                                              "@compute @workgroup_size(1, 1, 1) fn csMain() { gOut[0] = textureLoad(gArray, vec2<i32>(0, 0), i32(1), i32(0)).x; }\n";
    const r::ShaderBinding bindings[] = {{"gArray", r::BindingKind::Texture, 0, 3, 0, false, {jage::core::TextureShape::Texture2DArray, jage::core::TextureValue::Float}},
                                         {"gOut", r::BindingKind::StorageBuffer, 0, 4, 0, true, {}}};
    r::ShaderDesc sd;
    sd.stage = r::ShaderStage::Compute;
    sd.code = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(kCode.data()), kCode.size());
    sd.entry = "csMain";
    sd.bindings = bindings;
    sd.name = "texture-kinds";
    const std::unique_ptr<r::ShaderObject> cs = dev.create_shader(sd);
    if (cs == nullptr) { ++g.failures; return; }
    r::ComputePipelineDesc cd;
    cd.compute = cs.get();
    cd.name = "reads-an-array";
    const r::PipelineHandle pipe = dev.create_compute_pipeline(cd);
    r::TextureDesc td;
    td.width = td.height = 2;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest;
    td.name = "plain";
    const r::TextureHandle plain = dev.create_texture(td);
    td.type = r::TextureType::Texture2DArray;
    td.layers = 2;
    td.name = "layered";
    const r::TextureHandle layered = dev.create_texture(td);
    r::BufferDesc bd;
    bd.size = 16;
    bd.usage = r::BufferUsage::Storage;
    bd.name = "texture-kinds-out";
    const r::BufferHandle out = dev.create_buffer(bd);
    const auto run = [&](r::TextureHandle texture, std::uint64_t skipped, std::string_view want) {
        const std::uint64_t before = r::webgpu::stats(dev).draws_skipped;
        RhiErrors errors;
        r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "texture-kinds");
        cl->begin();
        cl->begin_compute_pass(r::ComputePassDesc{});
        cl->set_pipeline(pipe);
        cl->set_parameter_buffer(r::BindingKind::StorageBuffer, 4, out, 0);
        for (int i = 0; i < 2; ++i) {
            cl->set_parameter_texture(r::BindingKind::Texture, 3, texture, r::TextureRange{});
            cl->dispatch(1, 1, 1);
        }
        cl->end_compute_pass();
        cl->end();
        r::CommandList* lists[] = {cl};
        (void)dev.submit(r::QueueType::Graphics, lists);
        dev.destroy_command_list(cl);
        const std::uint64_t refused = r::webgpu::stats(dev).draws_skipped - before;
        const bool ok = refused == skipped && (want.empty() ? errors.text.empty() : errors.has(want) && errors.lines() == 1);
        std::printf("    texture kinds: %llu of 2 dispatches skipped, %s%s", static_cast<unsigned long long>(refused), ok ? "as expected" : "unexpected", errors.text.empty() ? "\n" : (", " + errors.text).c_str());
        return ok;
    };
    const bool ok = pipe.valid() && plain.valid() && layered.valid() &&
                    run(plain, 2, "the pipeline reads-an-array reads slot 3 (gArray) as a 2D array texture of floats, the texture plain binds as a 2D texture of floats (rgba8-unorm)") && run(plain, 2, "") &&
                    run(layered, 0, "");
    if (ok) ++g.passed;
    else ++g.failures;
    dev.destroy(plain);
    dev.destroy(layered);
    dev.destroy(out);
    if (pipe.valid()) dev.destroy(pipe);
    dev.poll_completions();
}

void step(void*) {
    if (++g.steps > 20000) { std::printf("reference_webgpu: no answer from the browser after 20000 steps\n"); finish(1); return; }
    if (g.device == nullptr) {
        const r::webgpu::Start s = r::webgpu::device_state();
        if (s == r::webgpu::Start::Failed) { std::printf("reference_webgpu: %s\n", r::webgpu::device_failure().c_str()); finish(1); return; }
        if (s == r::webgpu::Start::Ready) {
            r::DeviceDesc dd;
            dd.backend = r::Backend::WebGpu;
            dd.prefer_native = false;
            g.device = r::create_device(dd);
            if (g.device == nullptr) { finish(1); return; }
            attachment_and_copies(*g.device);
            start_capture(*g.device);
            const r::Capabilities& caps = g.device->capabilities();
            std::printf("reference_webgpu: %s, class %d, timestamps %d\n", caps.device_name.c_str(), static_cast<int>(caps.device_class), caps.timestamps ? 1 : 0);
        }
        emscripten_set_timeout(step, 1, nullptr);
        return;
    }
    g.device->poll_completions();
    if (!g.device->lost_reason().empty()) { finish(3); return; }
    if (g.capture_buffer.valid()) {
        if (g.capture.pending(*g.device)) { emscripten_set_timeout(step, 1, nullptr); return; }
        std::vector<std::uint8_t> pixels;
        if (!g.capture.unpack(*g.device, g.capture_buffer, 1, 1, 0, r::Format::RGBA8Unorm, pixels) ||
            pixels != std::vector<std::uint8_t>{17, 83, 169, 255}) ++g.failures;
        g.device->destroy(g.capture_buffer);
        g.capture_buffer = {};
    }
    const std::span<const r::ReferenceCase> cases = r::reference_cases();
    if (g.waiting) {
        if (!g.device->readback_ready(g.run.ticket)) { emscripten_set_timeout(step, 1, nullptr); return; }
        const r::ReferenceCase& c = cases[g.next];
        std::vector<std::uint8_t> out;
        std::string error;
        if (!r::finish_reference(*g.device, g.run, out, error)) { std::printf("    %s: %s\n", std::string(c.name).c_str(), error.c_str()); ++g.failures; }
        else compare(c, out);
        g.waiting = false;
        ++g.next;
    }
    if (g.next >= cases.size()) {
        targets();
        units();
        texture_kinds();
        const r::webgpu::Stats st = r::webgpu::stats(*g.device);
        std::printf("reference_webgpu: %llu submits, %llu bind groups, %llu pipelines, %llu read-backs, %llu validation errors\n", static_cast<unsigned long long>(st.submits),
                    static_cast<unsigned long long>(st.bind_groups), static_cast<unsigned long long>(st.pipelines), static_cast<unsigned long long>(st.readbacks_done),
                    static_cast<unsigned long long>(st.uncaptured_errors));
        if (st.uncaptured_errors != 0) ++g.failures;
        finish(g.failures == 0 && g.passed == static_cast<int>(cases.size()) + 4 ? 0 : 1);
        return;
    }
    std::string error;
    if (!r::start_reference(*g.device, cases[g.next], g.run, error)) {
        std::printf("    %s: %s\n", std::string(cases[g.next].name).c_str(), error.c_str());
        ++g.failures;
        ++g.next;
    } else g.waiting = true;
    emscripten_set_timeout(step, 1, nullptr);
}

}  // namespace

int main() {
    jage::test::install_sink();
    jage::shaders::set_cache_directory("/jage/cache");
    jage::shaders::set_engine_library_path("/jage/library");
    r::webgpu::request_device();
    emscripten_set_timeout(step, 1, nullptr);
    emscripten_exit_with_live_runtime();
    return 0;
}
