// Scenes every backend renders identically; shared by the tests, the probe and `jage rhi-reference`.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <source_location>
#include <string>
#include <type_traits>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/frame_uploads.hpp"
#include "jage/rhi/rhi.hpp"
#include "common/device_base.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::rhi {
namespace {

constexpr ReferenceCase kCases[] = {
    {"clear", 64, 64, false, false},
    {"triangle", 64, 64, true, false},
    {"textured", 64, 64, true, false},
    {"depth", 64, 64, true, false},
    {"blend", 64, 64, true, false},
    {"compute", 64, 1, true, true},
};

BindingKind kind_of(shaders::BindingKind k) {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return BindingKind::Texture;
        case shaders::BindingKind::Sampler: return BindingKind::Sampler;
        case shaders::BindingKind::StorageBuffer: return BindingKind::StorageBuffer;
        case shaders::BindingKind::StorageTexture: return BindingKind::StorageTexture;
        case shaders::BindingKind::PushConstant: return BindingKind::PushConstants;
        case shaders::BindingKind::Unknown: return BindingKind::StorageBuffer;
    }
    return BindingKind::StorageBuffer;
}

struct CompiledShader {
    shaders::CompileResult result;
    std::vector<ShaderBinding> bindings;
    std::unique_ptr<ShaderObject> object;
};

constinit thread_local ReferenceOptions t_options;  // the options of the render_reference call in flight on this thread
constinit thread_local ReferenceRun* t_run = nullptr;  // the run its case hands the read-back to

bool build_shader(Device& dev, std::string_view file, std::string_view entry, ShaderStage stage, CompiledShader& out, std::string& error, std::source_location where = std::source_location::current()) {
    shaders::CompileRequest req;
    req.site = shaders::site_of(where);
    req.profile = std::string(t_options.profile);
    req.source_path = platform::join(platform::join(shaders::engine_library_path(), "rhi"), std::string(file));
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.entry = std::string(entry);
    req.stage = stage == ShaderStage::Vertex ? shaders::Stage::Vertex : stage == ShaderStage::Fragment ? shaders::Stage::Fragment : shaders::Stage::Compute;
    req.target = shader_target(dev);
    out.result = shaders::compile(req);
    if (!out.result.ok) { error = "shader " + std::string(file) + ": " + out.result.diagnostics; return false; }
    for (const shaders::Binding& b : out.result.bindings) out.bindings.push_back(ShaderBinding{b.name, kind_of(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    ShaderDesc sd;
    sd.stage = stage;
    sd.code = out.result.code;
    sd.entry = entry;
    sd.bindings = out.bindings;
    if (out.result.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) sd.threadgroup[i] = out.result.threadgroup[static_cast<std::size_t>(i)];
    sd.code_hash = out.result.key;
    sd.name = file;
    out.object = dev.create_shader(sd);
    if (out.object == nullptr) { error = "create_shader failed for " + std::string(file); return false; }
    return true;
}

struct Frame {
    Device& dev;
    TextureHandle color, depth;
    BufferHandle readback;
    std::uint32_t w, h;
    Frame(Device& d, std::uint32_t width, std::uint32_t height, bool with_depth) : dev(d), w(width), h(height) {
        TextureDesc td;
        td.width = w; td.height = h;
        td.format = Format::RGBA8Unorm;
        td.usage = TextureUsage::RenderTarget | TextureUsage::CopySource;
        td.name = "reference-color";
        color = dev.create_texture(td);
        if (with_depth) {
            TextureDesc dd;
            dd.width = w; dd.height = h;
            dd.format = Format::D32Float;
            dd.usage = TextureUsage::DepthStencil;
            dd.name = "reference-depth";
            depth = dev.create_texture(dd);
        }
        BufferDesc rb;
        rb.size = static_cast<std::uint64_t>(w) * h * 4;
        rb.memory = MemoryKind::Readback;
        rb.usage = BufferUsage::CopyDest;
        rb.name = "reference-readback";
        readback = dev.create_buffer(rb);
    }
    ~Frame() {
        dev.destroy(color);
        if (depth.valid()) dev.destroy(depth);
        if (readback.valid()) dev.destroy(readback);
    }
    void to_render(CommandList* cl) const {
        TextureBarrier tb[2];
        std::uint32_t n = 0;
        tb[n++] = TextureBarrier{color, ResourceState::Common, ResourceState::RenderTarget};
        if (depth.valid()) tb[n++] = TextureBarrier{depth, ResourceState::Common, ResourceState::DepthWrite};
        cl->barrier(std::span<const TextureBarrier>(tb, n), {});
    }
    void to_copy(CommandList* cl) const {
        const TextureBarrier tb[] = {{color, ResourceState::RenderTarget, ResourceState::CopySource}};
        cl->barrier(tb, {});
    }
    RenderPassDesc pass(const float* clear) const {
        RenderPassDesc rp;
        rp.name = "reference";
        rp.color_count = 1;
        rp.colors[0].texture = color;
        std::memcpy(rp.colors[0].clear, clear, 16);
        if (depth.valid()) { rp.depth.texture = depth; rp.depth.load = LoadOp::Clear; rp.depth.store = StoreOp::DontCare; }
        return rp;
    }
    // the helpers outside a reference case read at once (desktop and GL devices)
    void read(std::vector<std::uint8_t>& out) {
        out.resize(static_cast<std::size_t>(w) * h * 4);
        const void* p = dev.map(readback);
        if (p != nullptr) std::memcpy(out.data(), p, out.size());
        dev.unmap(readback);
    }
    // the read-back buffer goes to the run, which reads it once the device answers
    void hand_over() {
        t_run->readback = readback;
        t_run->bytes = static_cast<std::uint64_t>(w) * h * 4;
        t_run->ticket = dev.request_readback(readback);
        readback = {};
    }
};

BufferHandle vertex_buffer(Device& dev, std::span<const float> data) {
    BufferDesc bd;
    bd.size = data.size_bytes();
    bd.usage = BufferUsage::Vertex;
    bd.memory = MemoryKind::Upload;
    bd.name = "reference-vertices";
    return dev.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(data.data()), data.size_bytes()));
}

bool run_graphics(Device& dev, CommandList* cl, Frame& f, std::vector<std::uint8_t>& out) {
    f.to_copy(cl);
    TextureRegion all;
    cl->copy_texture_to_buffer(f.color, all, f.readback, 0, f.w * 4);
    cl->end();
    CommandList* lists[] = {cl};
    const std::uint64_t fence = dev.submit(QueueType::Graphics, lists);
    dev.wait(QueueType::Graphics, fence);
    if (t_run != nullptr) f.hand_over();
    else f.read(out);
    return true;
}

bool case_clear(Device& dev, const ReferenceCase& c, std::vector<std::uint8_t>& out, std::string&) {
    Frame f(dev, c.width, c.height, false);
    CommandList* cl = dev.create_command_list(QueueType::Graphics, "reference-clear");
    cl->begin();
    const float clear[4] = {0.2f, 0.4f, 0.6f, 1.0f};
    f.to_render(cl);
    cl->begin_render_pass(f.pass(clear));
    cl->end_render_pass();
    run_graphics(dev, cl, f, out);
    dev.destroy_command_list(cl);
    return true;
}

struct FlatPush { float color[4]; float offset[4]; };

bool flat_pipeline(Device& dev, CompiledShader& vs, CompiledShader& fs, PipelineHandle& pipe, bool depth, bool blend, std::string& error) {
    if (!build_shader(dev, "flat.slang", "vsMain", ShaderStage::Vertex, vs, error)) return false;
    if (!build_shader(dev, "flat.slang", "fsMain", ShaderStage::Fragment, fs, error)) return false;
    static const VertexAttribute attrs[] = {{0, VertexFormat::Float3, 0, 0, "POSITION", 0}};
    static const VertexBufferLayout layouts[] = {{12, false}};
    GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.fragment = fs.object.get();
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.raster.cull = CullMode::None;
    pd.color_formats[0] = Format::RGBA8Unorm;
    if (depth) { pd.depth_format = Format::D32Float; pd.depth.test = true; pd.depth.write = true; pd.depth.compare = CompareOp::Less; }
    if (blend) { pd.blend[0].enabled = true; pd.blend[0].src_color = BlendFactor::SrcAlpha; pd.blend[0].dst_color = BlendFactor::OneMinusSrcAlpha; pd.blend[0].src_alpha = BlendFactor::One; pd.blend[0].dst_alpha = BlendFactor::Zero; }
    pd.name = "reference-flat";
    pipe = dev.create_graphics_pipeline(pd);
    if (!pipe.valid()) { error = "create_graphics_pipeline failed"; return false; }
    return true;
}

bool case_triangle(Device& dev, const ReferenceCase& c, std::vector<std::uint8_t>& out, std::string& error) {
    CompiledShader vs, fs;
    PipelineHandle pipe;
    if (!flat_pipeline(dev, vs, fs, pipe, false, false, error)) return false;
    const float verts[] = {-0.8f, -0.8f, 0.5f, 0.8f, -0.8f, 0.5f, 0.0f, 0.8f, 0.5f};
    const BufferHandle vb = vertex_buffer(dev, verts);
    Frame f(dev, c.width, c.height, false);
    CommandList* cl = dev.create_command_list(QueueType::Graphics, "reference-triangle");
    cl->begin();
    const float clear[4] = {0, 0, 0, 1};
    f.to_render(cl);
    cl->begin_render_pass(f.pass(clear));
    cl->set_pipeline(pipe);
    cl->set_viewport(Viewport{0, 0, static_cast<float>(c.width), static_cast<float>(c.height), 0, 1});
    cl->set_scissor(Rect{0, 0, c.width, c.height});
    cl->set_vertex_buffer(0, vb, 0);
    FlatPush push{{1.0f, 0.5f, 0.0f, 1.0f}, {0, 0, 0, 0}};
    cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
    cl->draw(3, 1, 0, 0);
    cl->end_render_pass();
    run_graphics(dev, cl, f, out);
    dev.destroy_command_list(cl);
    dev.destroy(vb);
    dev.destroy(pipe);
    return true;
}

bool case_depth_or_blend(Device& dev, const ReferenceCase& c, std::vector<std::uint8_t>& out, std::string& error, bool depth) {
    CompiledShader vs, fs;
    PipelineHandle pipe;
    if (!flat_pipeline(dev, vs, fs, pipe, depth, !depth, error)) return false;
    // two overlapping triangles; with depth the first (nearer, z 0.3) wins, with blending the second is half transparent over the first
    const float verts[] = {-0.9f, -0.9f, 0.3f, 0.5f, -0.9f, 0.3f, -0.2f, 0.9f, 0.3f,
                           -0.5f, -0.9f, 0.6f, 0.9f, -0.9f, 0.6f, 0.2f, 0.9f, 0.6f};
    const BufferHandle vb = vertex_buffer(dev, verts);
    Frame f(dev, c.width, c.height, depth);
    CommandList* cl = dev.create_command_list(QueueType::Graphics, depth ? "reference-depth" : "reference-blend");
    cl->begin();
    cl->push_marker(depth ? "depth" : "blend");
    const float clear[4] = {0, 0, 0, 1};
    f.to_render(cl);
    cl->begin_render_pass(f.pass(clear));
    cl->set_pipeline(pipe);
    cl->set_viewport(Viewport{0, 0, static_cast<float>(c.width), static_cast<float>(c.height), 0, 1});
    cl->set_scissor(Rect{0, 0, c.width, c.height});
    cl->set_vertex_buffer(0, vb, 0);
    FlatPush a{{1.0f, 0.0f, 0.0f, 1.0f}, {0, 0, 0, 0}};
    cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&a), sizeof a));
    cl->draw(3, 1, 0, 0);
    FlatPush b{{0.0f, 0.0f, 1.0f, 0.5f}, {0, 0, 0, 0}};
    cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&b), sizeof b));
    cl->draw(3, 1, 3, 0);
    cl->end_render_pass();
    cl->pop_marker();
    run_graphics(dev, cl, f, out);
    dev.destroy_command_list(cl);
    dev.destroy(vb);
    dev.destroy(pipe);
    return true;
}

bool case_textured(Device& dev, const ReferenceCase& c, std::vector<std::uint8_t>& out, std::string& error) {
    CompiledShader vs, fs;
    if (!build_shader(dev, "textured.slang", "vsMain", ShaderStage::Vertex, vs, error)) return false;
    if (!build_shader(dev, "textured.slang", "fsMain", ShaderStage::Fragment, fs, error)) return false;
    static const VertexAttribute attrs[] = {{0, VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, VertexFormat::Float2, 12, 0, "TEXCOORD", 0}};
    static const VertexBufferLayout layouts[] = {{20, false}};
    GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.fragment = fs.object.get();
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.raster.cull = CullMode::None;
    pd.topology = PrimitiveTopology::TriangleStrip;
    pd.name = "reference-textured";
    const PipelineHandle pipe = dev.create_graphics_pipeline(pd);
    if (!pipe.valid()) { error = "create_graphics_pipeline failed"; return false; }
    // a 2x2 checker: red, green / blue, white
    const std::uint8_t pixels[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255};
    TextureDesc td;
    td.width = 2; td.height = 2;
    td.format = Format::RGBA8Unorm;
    td.usage = TextureUsage::Sampled | TextureUsage::Bindless | TextureUsage::CopyDest;
    td.name = "reference-checker";
    // The checker gets an alias in the requested window; a black texture made first blackens a draw without the switch.
    TextureHandle pad;
    std::uint32_t texture_index = kInvalidBindless;
    if (t_options.texture_window != 0) {
        TextureDesc pd2;
        pd2.usage = TextureUsage::Sampled | TextureUsage::Bindless;
        pd2.residency = BindlessResidency::Window;
        pd2.name = "reference-window-pad";
        pad = dev.create_texture(pd2);
        td.residency = BindlessResidency::Window;
    }
    const TextureHandle tex = dev.create_texture(td, pixels);
    texture_index = dev.bindless_index(tex);
    if (t_options.texture_window != 0) {
        texture_index = dev.bindless_alias(texture_index, t_options.texture_window);
        const Capabilities& caps = dev.capabilities();
        const std::uint32_t primary = dev.bindless_index(tex);
        // on a table device the alias sits at another place of its window than the primary in window 0; on texture slots in another window
        const bool apart = caps.window_first > 0 ? texture_index != primary : texture_index % caps.window_handles != primary % caps.window_handles;
        if (texture_index == kInvalidBindless || bindless_window(texture_index, caps) != t_options.texture_window || !apart) {
            error = "no bindless texture index in the requested window apart from the window-0 one";
            dev.destroy(tex);
            dev.destroy(pad);
            dev.destroy(pipe);
            return false;
        }
    }
    SamplerDesc sd;
    sd.min = sd.mag = sd.mip = Filter::Nearest;
    sd.u = sd.v = AddressMode::ClampToEdge;
    const SamplerHandle samp = dev.create_sampler(sd);
    dev.set_table_sampler(texture_index, samp);  // texture slots bind a texture's sampler by its index (manual 08, "OpenGL ES device")
    struct Material { std::uint32_t texture, sampler; float pad[2]; float tint[4]; };
    const Material mats[2] = {{0, 0, {0, 0}, {0, 0, 0, 0}}, {texture_index, dev.bindless_index(samp), {0, 0}, {1.0f, 1.0f, 1.0f, 1.0f}}};
    BufferDesc mb;
    mb.size = sizeof mats;
    mb.usage = BufferUsage::Storage;
    mb.memory = MemoryKind::Upload;
    mb.name = "reference-materials";
    const BufferHandle materials = dev.create_buffer(mb, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(mats), sizeof mats));
    const float verts[] = {-0.75f, -0.75f, 0.5f, 0, 1, 0.75f, -0.75f, 0.5f, 1, 1, -0.75f, 0.75f, 0.5f, 0, 0, 0.75f, 0.75f, 0.5f, 1, 0};
    const BufferHandle vb = vertex_buffer(dev, verts);
    std::uint32_t slot = 0;
    for (const ShaderBinding& b : fs.bindings) if (b.name == "gMaterials") slot = b.slot;
    Frame f(dev, c.width, c.height, false);
    CommandList* cl = dev.create_command_list(QueueType::Graphics, "reference-textured");
    cl->begin();
    const float clear[4] = {0.1f, 0.1f, 0.1f, 1};
    const TextureBarrier sampled[] = {{tex, ResourceState::CopyDest, ResourceState::ShaderRead}};
    cl->barrier(sampled, {});
    f.to_render(cl);
    // a global read is declared, a window texture is read through the list's window (manual 08, "OpenGL ES device")
    if (t_options.texture_window == 0) cl->use_resources(std::span<const TextureHandle>(&tex, 1), {});
    cl->begin_render_pass(f.pass(clear));
    cl->set_pipeline(pipe);
    cl->set_viewport(Viewport{0, 0, static_cast<float>(c.width), static_cast<float>(c.height), 0, 1});
    cl->set_scissor(Rect{0, 0, c.width, c.height});
    cl->set_vertex_buffer(0, vb, 0);
    cl->set_parameter_buffer(BindingKind::StorageBuffer, slot, materials, 0);
    if (t_options.texture_window != 0) cl->set_bindless_window(t_options.texture_window, 0);
    const std::uint32_t push[4] = {1, 0, 0, 0};
    cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
    cl->draw(4, 1, 0, 0);
    cl->end_render_pass();
    run_graphics(dev, cl, f, out);
    dev.destroy_command_list(cl);
    dev.destroy(vb);
    dev.destroy(materials);
    dev.set_table_sampler(texture_index, {});
    dev.destroy(samp);
    dev.destroy(tex);
    if (pad.valid()) dev.destroy(pad);
    dev.destroy(pipe);
    return true;
}

bool case_compute(Device& dev, const ReferenceCase& c, std::vector<std::uint8_t>& out, std::string& error) {
    CompiledShader cs;
    if (!build_shader(dev, "compute.slang", "csMain", ShaderStage::Compute, cs, error)) return false;
    ComputePipelineDesc cd;
    cd.compute = cs.object.get();
    cd.name = "reference-compute";
    const PipelineHandle pipe = dev.create_compute_pipeline(cd);
    if (!pipe.valid()) { error = "create_compute_pipeline failed"; return false; }
    std::vector<float> data(c.width);
    for (std::uint32_t i = 0; i < c.width; ++i) data[i] = static_cast<float>(i);
    BufferDesc bd;
    bd.size = data.size() * 4;
    bd.usage = BufferUsage::Storage | BufferUsage::CopySource;
    bd.memory = MemoryKind::Device;  // a UAV lives in device memory; the initial data is uploaded by the device
    bd.name = "reference-data";
    const BufferHandle buf = dev.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(data.data()), data.size() * 4));
    const float source_value = 1000.0f;
    BufferDesc sb;
    sb.size = 16;
    sb.usage = BufferUsage::Storage | BufferUsage::Bindless;
    sb.memory = MemoryKind::Upload;
    sb.name = "reference-source";
    const BufferHandle source = dev.create_buffer(sb, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&source_value), 4));
    BufferDesc rb;
    rb.size = bd.size;
    rb.usage = BufferUsage::CopyDest;
    rb.memory = MemoryKind::Readback;
    rb.name = "reference-readback";
    const BufferHandle readback = dev.create_buffer(rb);
    std::uint32_t slot = 0, source_slot = 0;
    bool source_parameter = false;
    for (const ShaderBinding& b : cs.bindings) {
        if (b.name == "gData") slot = b.slot;
        if (b.name == "gSource") { source_slot = b.slot; source_parameter = true; }
    }
    const QueryPoolHandle pool = dev.create_query_pool(2);
    CommandList* cl = dev.create_command_list(QueueType::Compute, "reference-compute");
    cl->begin();
    ComputePassDesc cp;
    cp.name = "double";
    cp.timestamps = pool;
    cp.timestamp_begin = 0;
    cp.timestamp_end = 1;
    const BufferBarrier to_uav[] = {{buf, ResourceState::Common, ResourceState::ShaderWrite}};
    cl->barrier({}, to_uav);
    cl->begin_compute_pass(cp);
    cl->set_pipeline(pipe);
    cl->set_parameter_buffer(BindingKind::StorageBuffer, slot, buf, 0);
    if (source_parameter) cl->set_parameter_buffer(BindingKind::StorageBuffer, source_slot, source, 0);
    const std::uint32_t push[4] = {c.width, dev.bindless_index(source), 0, 0};
    cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
    cl->dispatch((c.width + 63) / 64, 1, 1);
    cl->end_compute_pass();
    const BufferBarrier to_copy[] = {{buf, ResourceState::ShaderWrite, ResourceState::CopySource}};
    cl->barrier({}, to_copy);
    cl->copy_buffer(buf, 0, readback, 0, bd.size);
    cl->end();
    CommandList* lists[] = {cl};
    const std::uint64_t fence = dev.submit(QueueType::Compute, lists);
    dev.wait(QueueType::Compute, fence);
    (void)out;
    t_run->readback = readback;
    t_run->bytes = bd.size;
    t_run->ticket = dev.request_readback(readback);
    // timestamps are checked where the device has them; the WebGPU device resolves them with the read-back
    const bool timestamps = dev.capabilities().timestamps;
    t_run->after = [&dev, pool, timestamps](std::string& e) {
        std::uint64_t ts[2] = {0, 0};
        if (timestamps && (!dev.resolve_timestamps(pool, ts) || ts[1] < ts[0])) e = "timestamps did not resolve in order";
        dev.destroy(pool);
        return e.empty();
    };
    dev.destroy_command_list(cl);
    dev.destroy(source);
    dev.destroy(buf);
    dev.destroy(pipe);
    return true;
}

}  // namespace

std::span<const ReferenceCase> reference_cases() noexcept { return kCases; }

bool render_texture_texels(Device& dev, TextureHandle tex, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& out, std::string& error) {
    error.clear();
    t_options = ReferenceOptions{};
    if (width == 0 || height == 0 || width % 64 != 0 || !dev.alive(tex)) { error = "render_texture_texels: a live texture and a width that is a multiple of 64"; return false; }
    CompiledShader vs, fs;
    if (!build_shader(dev, "textured.slang", "vsMain", ShaderStage::Vertex, vs, error)) return false;
    if (!build_shader(dev, "textured.slang", "fsMain", ShaderStage::Fragment, fs, error)) return false;
    static const VertexAttribute attrs[] = {{0, VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, VertexFormat::Float2, 12, 0, "TEXCOORD", 0}};
    static const VertexBufferLayout layouts[] = {{20, false}};
    GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.fragment = fs.object.get();
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.raster.cull = CullMode::None;
    pd.topology = PrimitiveTopology::TriangleStrip;
    pd.name = "texture-texels";
    const PipelineHandle pipe = dev.create_graphics_pipeline(pd);
    if (!pipe.valid()) { error = "create_graphics_pipeline failed"; return false; }
    SamplerDesc sd;
    sd.min = sd.mag = sd.mip = Filter::Nearest;
    sd.u = sd.v = AddressMode::ClampToEdge;
    const SamplerHandle samp = dev.create_sampler(sd);
    struct Material { std::uint32_t texture, sampler; float pad[2]; float tint[4]; };
    const Material mats[2] = {{0, 0, {0, 0}, {0, 0, 0, 0}}, {dev.bindless_index(tex), dev.bindless_index(samp), {0, 0}, {1.0f, 1.0f, 1.0f, 1.0f}}};
    BufferDesc mb;
    mb.size = sizeof mats;
    mb.usage = BufferUsage::Storage;
    mb.memory = MemoryKind::Upload;
    mb.name = "texture-texels-materials";
    const BufferHandle materials = dev.create_buffer(mb, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(mats), sizeof mats));
    // the whole viewport: each pixel's centre is a texel's centre
    const float verts[] = {-1.0f, -1.0f, 0.5f, 0, 1, 1.0f, -1.0f, 0.5f, 1, 1, -1.0f, 1.0f, 0.5f, 0, 0, 1.0f, 1.0f, 0.5f, 1, 0};
    const BufferHandle vb = vertex_buffer(dev, verts);
    std::uint32_t slot = 0;
    for (const ShaderBinding& b : fs.bindings) if (b.name == "gMaterials") slot = b.slot;
    dev.begin_frame();
    {
        Frame f(dev, width, height, false);
        CommandList* cl = dev.create_command_list(QueueType::Graphics, "texture-texels");
        cl->begin();
        const float clear[4] = {0, 0, 0, 0};
        const TextureBarrier sampled[] = {{tex, ResourceState::CopyDest, ResourceState::ShaderRead}};
        cl->barrier(sampled, {});
        f.to_render(cl);
        // a bindless read: the GL device binds only what the pass declares, others read white
        cl->use_resources(std::span<const TextureHandle>(&tex, 1), {});
        cl->begin_render_pass(f.pass(clear));
        cl->set_pipeline(pipe);
        cl->set_viewport(Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        cl->set_scissor(Rect{0, 0, width, height});
        cl->set_vertex_buffer(0, vb, 0);
        cl->set_parameter_buffer(BindingKind::StorageBuffer, slot, materials, 0);
        const std::uint32_t push[4] = {1, 0, 0, 0};
        cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
        cl->draw(4, 1, 0, 0);
        cl->end_render_pass();
        run_graphics(dev, cl, f, out);
        dev.destroy_command_list(cl);
    }
    dev.end_frame();
    dev.wait_idle();
    dev.destroy(vb);
    dev.destroy(materials);
    dev.destroy(samp);
    dev.destroy(pipe);
    return true;
}

bool render_reference(Device& dev, const ReferenceCase& c, std::vector<std::uint8_t>& out, std::string& error, const ReferenceOptions& options) {
    ReferenceRun run;
    if (!start_reference(dev, c, run, error, options)) return false;
    if (!dev.readback_ready(run.ticket)) dev.poll_completions();
    if (!dev.readback_ready(run.ticket)) {
        error = "the device reads back asynchronously: start_reference and finish_reference across frame callbacks (manual 08, \"Read-back\")";
        if (run.readback.valid()) dev.destroy(run.readback);
        return false;
    }
    return finish_reference(dev, run, out, error);
}

bool finish_reference(Device& dev, ReferenceRun& run, std::vector<std::uint8_t>& out, std::string& error) {
    error.clear();
    if (!run.readback.valid() || !dev.readback_ready(run.ticket)) { error = "finish_reference: the read-back is not ready"; return false; }
    out.resize(static_cast<std::size_t>(run.bytes));
    const void* p = dev.map(run.readback);
    if (p != nullptr) std::memcpy(out.data(), p, out.size());
    dev.unmap(run.readback);
    dev.destroy(run.readback);
    run.readback = {};
    bool ok = p != nullptr;
    if (run.after) ok = run.after(error) && ok;
    run.after = nullptr;
    return ok;
}

bool start_reference(Device& dev, const ReferenceCase& c, ReferenceRun& run, std::string& error, const ReferenceOptions& options) {
    error.clear();
    run = ReferenceRun{};
    t_options = options;
    t_run = &run;
    struct Reset { ~Reset() { t_options = ReferenceOptions{}; t_run = nullptr; } } reset;
    std::vector<std::uint8_t> out;
    dev.begin_frame();
    bool ok = false;
    if (c.name == "clear") ok = case_clear(dev, c, out, error);
    else if (c.name == "triangle") ok = case_triangle(dev, c, out, error);
    else if (c.name == "textured") ok = case_textured(dev, c, out, error);
    else if (c.name == "depth") ok = case_depth_or_blend(dev, c, out, error, true);
    else if (c.name == "blend") ok = case_depth_or_blend(dev, c, out, error, false);
    else if (c.name == "compute") ok = case_compute(dev, c, out, error);
    else error = "unknown reference case";
    dev.end_frame();
    dev.wait_idle();
    return ok;
}

bool bench_empty_indirect(Device& dev, const EmptyIndirectBench& spec, EmptyIndirectResult& out, std::string& error) {
    out = EmptyIndirectResult{};
    if (!dev.capabilities().timestamps) { error = "the device takes no timestamps"; return false; }
    if (spec.draws == 0 || spec.frames < 2 || spec.width == 0 || spec.height == 0) { error = "draws, two frames or more and a size"; return false; }
    CompiledShader vs, fs;
    PipelineHandle pipe;
    if (!flat_pipeline(dev, vs, fs, pipe, false, false, error)) return false;
    const float verts[] = {-0.5f, -0.5f, 0.5f, 0.5f, -0.5f, 0.5f, 0.0f, 0.5f, 0.5f};
    const BufferHandle vb = vertex_buffer(dev, verts);
    const std::uint32_t indices[] = {0, 1, 2};
    BufferDesc ib;
    ib.size = sizeof indices;
    ib.usage = BufferUsage::Index;
    ib.memory = MemoryKind::Upload;
    ib.name = "bench-indices";
    const BufferHandle index = dev.create_buffer(ib, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(indices), sizeof indices));
    // the renderer's record: index count, instance count, first index, base vertex, first instance
    std::vector<std::uint32_t> args(static_cast<std::size_t>(spec.draws) * 5, 0);
    for (std::uint32_t i = 0; i < spec.draws; ++i) args[static_cast<std::size_t>(i) * 5] = 3;
    BufferDesc ab;
    ab.size = args.size() * 4;
    ab.usage = BufferUsage::Indirect | BufferUsage::Storage;
    ab.memory = MemoryKind::Upload;
    ab.name = "bench-indirect";
    const BufferHandle indirect = dev.create_buffer(ab, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(args.data()), args.size() * 4));
    TextureDesc td;
    td.width = spec.width; td.height = spec.height;
    td.format = Format::RGBA8Unorm;
    td.usage = TextureUsage::RenderTarget;
    td.name = "bench-target";
    const TextureHandle target = dev.create_texture(td);
    const QueryPoolHandle pool = dev.create_query_pool(4);
    std::vector<double> empty, drawn, record;
    for (std::uint32_t f = 0; f < spec.frames && error.empty(); ++f) {
        dev.begin_frame();
        CommandList* cl = dev.create_command_list(QueueType::Graphics, "bench-empty-indirect");
        cl->begin();
        if (f == 0) { const TextureBarrier tb[] = {{target, ResourceState::Common, ResourceState::RenderTarget}}; cl->barrier(tb, {}); }
        RenderPassDesc rp;
        rp.name = "bench-empty";
        rp.color_count = 1;
        rp.colors[0].texture = target;
        rp.timestamps = pool; rp.timestamp_begin = 0; rp.timestamp_end = 1;
        cl->begin_render_pass(rp);
        cl->end_render_pass();
        rp.name = "bench-draws";
        rp.timestamp_begin = 2; rp.timestamp_end = 3;
        cl->begin_render_pass(rp);
        cl->set_pipeline(pipe);
        cl->set_viewport(Viewport{0, 0, static_cast<float>(spec.width), static_cast<float>(spec.height), 0, 1});
        cl->set_scissor(Rect{0, 0, spec.width, spec.height});
        cl->set_vertex_buffer(0, vb, 0);
        cl->set_index_buffer(index, IndexType::UInt32, 0);
        const FlatPush push{{1, 1, 1, 1}, {0, 0, 0, 0}};
        cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        const std::int64_t t0 = platform::monotonic_ns();
        for (std::uint32_t i = 0; i < spec.draws; ++i) cl->draw_indexed_indirect(indirect, static_cast<std::uint64_t>(i) * 20, 1, 20);
        const std::int64_t t1 = platform::monotonic_ns();
        cl->end_render_pass();
        cl->end();
        CommandList* lists[] = {cl};
        dev.wait(QueueType::Graphics, dev.submit(QueueType::Graphics, lists));
        dev.destroy_command_list(cl);
        dev.end_frame();
        std::uint64_t ns[4] = {};
        if (!dev.resolve_timestamps(pool, ns)) error = "the timestamps did not resolve";
        if (f == 0) continue;
        empty.push_back(static_cast<double>(ns[1] > ns[0] ? ns[1] - ns[0] : 0) / 1e6);
        drawn.push_back(static_cast<double>(ns[3] > ns[2] ? ns[3] - ns[2] : 0) / 1e6);
        record.push_back(static_cast<double>(t1 - t0) / 1e3);
    }
    dev.wait_idle();
    dev.destroy(pool);
    dev.destroy(target);
    dev.destroy(indirect);
    dev.destroy(index);
    dev.destroy(vb);
    dev.destroy(pipe);
    if (!error.empty()) return false;
    const auto median = [](std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
    out.empty_gpu_ms = median(empty);
    out.draws_gpu_ms = median(drawn);
    out.record_us = median(record);
    out.frames = static_cast<std::uint32_t>(drawn.size());
    return true;
}

std::vector<UploadBenchCase> upload_bench_cases() {
    return {{"glyph page R8 1024x1024 (1 MiB)", Format::R8Unorm, 1024, 1024},
            {"UI image RGBA8 256x256 (256 KiB)", Format::RGBA8Unorm, 256, 256},
            {"band RGBA8 1024x16 (64 KiB)", Format::RGBA8Unorm, 1024, 16},
            {"band RGBA8 1024x64 (256 KiB)", Format::RGBA8Unorm, 1024, 64},
            {"band RGBA8 1024x256 (1 MiB)", Format::RGBA8Unorm, 1024, 256},
            {"image RGBA8 2048x2048 (16 MiB)", Format::RGBA8Unorm, 2048, 2048}};
}

bool bench_uploads(Device& dev, const UploadBench& spec, const UploadBenchCase& c, std::vector<UploadBenchRun>& out, std::string& error) {
    out.clear();
    if (spec.runs == 0 || c.width == 0 || c.height == 0) { error = "runs and a size"; return false; }
    const std::uint32_t row = c.width * format_bytes_per_block(c.format), pitch = texture_copy_pitch(row);
    const std::vector<std::uint8_t> bytes(static_cast<std::size_t>(row) * c.height, 0x7f);
    BufferDesc big;
    big.size = std::uint64_t{256} << 20;
    big.usage = BufferUsage::CopySource | BufferUsage::CopyDest;
    big.name = "bench-busy";
    const BufferHandle a = dev.create_buffer(big), b = dev.create_buffer(big);
    BufferDesc sd;
    sd.size = static_cast<std::uint64_t>(pitch) * c.height;
    sd.memory = MemoryKind::Upload;
    sd.usage = BufferUsage::CopySource;
    sd.name = "bench-staging";
    const BufferHandle staging = dev.create_buffer(sd);
    TextureDesc td;
    td.format = c.format; td.width = c.width; td.height = c.height;
    td.usage = TextureUsage::Sampled | TextureUsage::Bindless | TextureUsage::CopyDest;
    td.name = "bench-upload";
    const TextureHandle target = dev.create_texture(td);
    CommandList* busy = dev.create_command_list(QueueType::Graphics, "bench-busy");
    CommandList* up = dev.create_command_list(QueueType::Graphics, "bench-upload");
    FrameUploads frame_uploads(dev, static_cast<std::uint64_t>(pitch) * c.height);  // the case in one band, through the frame path's ring
    // without a frame's GPU span (D3D12) two timestamps around each copy measure it
    FrameGpuSpanScope span_scope(dev);
    const bool stamped = !dev.capabilities().frame_gpu_span && dev.capabilities().timestamps;
    const QueryPoolHandle stamps = stamped ? dev.create_query_pool(4) : QueryPoolHandle{};
    const auto stamp_ms = [&](std::uint32_t first) {
        std::uint64_t ns[4] = {};
        if (!stamps.valid() || !dev.resolve_timestamps(stamps, ns) || ns[first] == 0 || ns[first + 1] < ns[first]) return -1.0;
        return static_cast<double>(ns[first + 1] - ns[first]) / 1e6;
    };
    auto* mapped = static_cast<std::uint8_t*>(dev.map(staging));
    if (!a.valid() || !b.valid() || !staging.valid() || !target.valid() || mapped == nullptr) error = "the bench's resources were not made";
    const auto ms = [](std::int64_t from, std::int64_t to) { return static_cast<double>(to - from) / 1e6; };
    const auto submit_busy = [&] {
        busy->begin();
        for (std::uint32_t i = 0; i < spec.busy_copies; ++i) busy->copy_buffer(a, 0, b, 0, big.size);  // one direction: each buffer in one copy state
        busy->end();
        CommandList* lists[] = {busy};
        return dev.submit(QueueType::Graphics, lists);
    };
    ResourceState state = ResourceState::Common;
    for (std::uint32_t run = 0; run < spec.runs && error.empty(); ++run) {
        UploadBenchRun r;
        dev.begin_frame();
        dev.wait_idle();
        std::int64_t t0 = platform::monotonic_ns();
        const TextureHandle idle = dev.create_texture(td, bytes);
        r.create_idle_ms = ms(t0, platform::monotonic_ns());
        t0 = platform::monotonic_ns();
        dev.wait(QueueType::Graphics, submit_busy());
        r.busy_ms = ms(t0, platform::monotonic_ns());
        (void)submit_busy();
        t0 = platform::monotonic_ns();
        const TextureHandle behind = dev.create_texture(td, bytes);
        r.create_busy_ms = ms(t0, platform::monotonic_ns());
        dev.wait_idle();
        dev.end_frame();
        dev.begin_frame();
        const std::uint64_t frame = dev.frame_index();
        t0 = platform::monotonic_ns();
        for (std::uint32_t y = 0; y < c.height; ++y) std::memcpy(mapped + static_cast<std::size_t>(y) * pitch, bytes.data() + static_cast<std::size_t>(y) * row, row);
        up->begin();
        if (stamps.valid()) up->write_timestamp(stamps, 0);
        const TextureBarrier to_copy[] = {{target, state, ResourceState::CopyDest}};
        up->barrier(to_copy, {});
        up->copy_buffer_to_texture(staging, 0, pitch, target, TextureRegion{});
        const TextureBarrier to_read[] = {{target, ResourceState::CopyDest, ResourceState::ShaderRead}};
        up->barrier(to_read, {});
        if (stamps.valid()) up->write_timestamp(stamps, 1);
        up->end();
        CommandList* lists[] = {up};
        const std::uint64_t value = dev.submit(QueueType::Graphics, lists);
        r.staged_cpu_ms = ms(t0, platform::monotonic_ns());
        state = ResourceState::ShaderRead;
        dev.wait(QueueType::Graphics, value);
        r.copy_roundtrip_ms = ms(t0, platform::monotonic_ns());
        dev.end_frame();
        dev.wait_idle();
        std::uint64_t ns = 0;
        if (dev.capabilities().frame_gpu_span) {
            for (int tries = 0; tries < 1000 && !dev.frame_gpu_span(frame, ns); ++tries) platform::sleep_ns(1000000);
            r.copy_gpu_ms = static_cast<double>(ns) / 1e6;
        } else r.copy_gpu_ms = stamp_ms(0);
        // the same rows through FrameUploads, as a frame of play records them
        dev.begin_frame();
        const std::uint64_t band_frame = dev.frame_index();
        std::vector<std::uint8_t> rows = bytes;
        t0 = platform::monotonic_ns();
        (void)frame_uploads.copy(target, TextureRegion{}, std::move(rows), state, ResourceState::ShaderRead);
        up->begin();
        if (stamps.valid()) up->write_timestamp(stamps, 2);
        (void)frame_uploads.record(*up, FrameUploads::Mode::Bounded);
        if (stamps.valid()) up->write_timestamp(stamps, 3);
        up->end();
        const std::uint64_t band_value = dev.submit(QueueType::Graphics, lists);
        r.frame_uploads_cpu_ms = ms(t0, platform::monotonic_ns());
        dev.wait(QueueType::Graphics, band_value);
        dev.end_frame();
        dev.wait_idle();
        if (dev.capabilities().frame_gpu_span) {
            ns = 0;
            for (int tries = 0; tries < 1000 && !dev.frame_gpu_span(band_frame, ns); ++tries) platform::sleep_ns(1000000);
            r.frame_uploads_gpu_ms = static_cast<double>(ns) / 1e6;
        } else r.frame_uploads_gpu_ms = stamp_ms(2);
        dev.destroy(idle);
        dev.destroy(behind);
        out.push_back(r);
    }
    dev.wait_idle();
    if (mapped != nullptr) dev.unmap(staging);
    dev.destroy_command_list(busy);
    dev.destroy_command_list(up);
    if (stamps.valid()) dev.destroy(stamps);
    dev.destroy(target);
    dev.destroy(staging);
    dev.destroy(a);
    dev.destroy(b);
    return error.empty();
}

bool flat_vertex(Device& dev, std::uint32_t& vertex, std::string& error) {
    error.clear();
    vertex = 0;
    CompiledShader vs, fs;
    if (!build_shader(dev, "flat.slang", "vsVertexId", ShaderStage::Vertex, vs, error) || !build_shader(dev, "flat.slang", "fsVertexId", ShaderStage::Fragment, fs, error)) return false;
    static const VertexAttribute attrs[] = {{0, VertexFormat::Float3, 0, 0, "POSITION", 0}};
    static const VertexBufferLayout layouts[] = {{12, false}};
    GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.fragment = fs.object.get();
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.raster.cull = CullMode::None;
    pd.color_formats[0] = Format::RGBA8Unorm;
    pd.name = "reference-flat-vertex";
    const PipelineHandle pipe = dev.create_graphics_pipeline(pd);
    if (!pipe.valid()) { error = "create_graphics_pipeline failed"; return false; }
    // one triangle over the whole frame, its three vertices 0, 1 and 2
    const float verts[] = {-1.0f, -1.0f, 0.5f, 3.0f, -1.0f, 0.5f, -1.0f, 3.0f, 0.5f};
    std::vector<std::uint8_t> out;
    dev.begin_frame();
    {
        const BufferHandle vb = vertex_buffer(dev, verts);
        Frame f(dev, 64, 64, false);
        CommandList* cl = dev.create_command_list(QueueType::Graphics, "reference-flat-vertex");
        cl->begin();
        const float clear[4] = {1, 1, 1, 1};
        f.to_render(cl);
        cl->begin_render_pass(f.pass(clear));
        cl->set_pipeline(pipe);
        cl->set_viewport(Viewport{0, 0, 64.0f, 64.0f, 0, 1});
        cl->set_scissor(Rect{0, 0, 64, 64});
        cl->set_vertex_buffer(0, vb, 0);
        cl->draw(3, 1, 0, 0);
        cl->end_render_pass();
        run_graphics(dev, cl, f, out);
        dev.destroy_command_list(cl);
        dev.destroy(vb);
    }
    dev.end_frame();
    dev.wait_idle();
    dev.destroy(pipe);
    for (std::size_t p = 0; p < out.size(); p += 4)
        if (out[p] != out[0] || out[p + 1] != 0) { error = "the triangle's pixels do not share one flat value"; return false; }
    if (out.empty() || out[0] > 2) { error = "no flat value from a vertex of the triangle"; return false; }
    vertex = out[0];
    return true;
}

bool draw_count_images(Device& dev, std::vector<std::uint8_t>& counted, std::vector<std::uint8_t>& direct, std::string& error) {
    if (!dev.capabilities().draw_count) { error = "the device has no draw counts"; return false; }
    CompiledShader vs, fs;
    PipelineHandle pipe;
    if (!flat_pipeline(dev, vs, fs, pipe, false, false, error)) return false;
    // one triangle per quadrant
    std::vector<float> verts;
    for (int q = 0; q < 4; ++q) {
        const float x = q % 2 == 0 ? -0.5f : 0.5f, y = q < 2 ? -0.5f : 0.5f;
        verts.insert(verts.end(), {x - 0.4f, y - 0.4f, 0.5f, x + 0.4f, y - 0.4f, 0.5f, x, y + 0.4f, 0.5f});
    }
    const BufferHandle vb = vertex_buffer(dev, verts);
    const std::uint32_t indices[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    BufferDesc ib;
    ib.size = sizeof indices;
    ib.usage = BufferUsage::Index;
    ib.memory = MemoryKind::Upload;
    ib.name = "draw-count-indices";
    const BufferHandle index = dev.create_buffer(ib, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(indices), sizeof indices));
    // record 0 lies before `first`, records 1 and 2 are the range's, 3 to 5 hold zero instances
    std::vector<DrawCountRecord> records(6);
    for (std::uint32_t i = 0; i < 3; ++i) { records[i].indices = 3; records[i].instances = 1; records[i].first_index = 3 * i + (i == 0 ? 9 : 0); }
    const DrawCountRange ranges[2] = {{0, 0}, {1, 2}};
    BufferDesc rd;
    rd.size = records.size() * sizeof(DrawCountRecord);
    rd.usage = BufferUsage::Indirect | BufferUsage::Storage;
    rd.memory = MemoryKind::Upload;
    rd.name = "draw-count-records";
    const BufferHandle rec = dev.create_buffer(rd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(records.data()), static_cast<std::size_t>(rd.size)));
    rd.size = sizeof ranges;
    rd.name = "draw-count-ranges";
    const BufferHandle rng = dev.create_buffer(rd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(ranges), sizeof ranges));
    for (int pass = 0; pass < 2; ++pass) {
        Frame f(dev, 64, 64, false);
        CommandList* cl = dev.create_command_list(QueueType::Graphics, "draw-count");
        cl->begin();
        const float clear[4] = {0, 0, 0, 1};
        f.to_render(cl);
        cl->begin_render_pass(f.pass(clear));
        cl->set_pipeline(pipe);
        cl->set_viewport(Viewport{0, 0, 64, 64, 0, 1});
        cl->set_scissor(Rect{0, 0, 64, 64});
        cl->set_vertex_buffer(0, vb, 0);
        cl->set_index_buffer(index, IndexType::UInt32, 0);
        // push word 0 is the instance base the D3D12 signature writes: 0 in both passes
        const FlatPush push{{0.0f, 1.0f, 0.5f, 1.0f}, {0, 0, 0, 0}};
        cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        // then a count of zero and record 0 by a plain indirect draw, which no count may limit
        if (pass == 0) { cl->draw_indexed_indirect_count(rec, 1, rng, sizeof(DrawCountRange), 5); cl->draw_indexed_indirect_count(rec, 3, rng, 0, 3); cl->draw_indexed_indirect(rec, 4, 1, 20); }
        else { cl->draw_indexed(3, 1, 3, 0, 0); cl->draw_indexed(3, 1, 6, 0, 0); cl->draw_indexed(3, 1, 9, 0, 0); }
        cl->end_render_pass();
        run_graphics(dev, cl, f, pass == 0 ? counted : direct);
        dev.destroy_command_list(cl);
    }
    dev.wait_idle();
    dev.destroy(rng);
    dev.destroy(rec);
    dev.destroy(index);
    dev.destroy(vb);
    dev.destroy(pipe);
    return true;
}

bool alpha_coverage_image(Device& dev, bool alpha_to_coverage, std::vector<std::uint8_t>& out, std::string& error) {
    error.clear();
    if (supported_samples(dev.capabilities(), 4) != 4) { error = "the device has no 4-sample targets"; return false; }
    CompiledShader vs, fs;
    if (!build_shader(dev, "flat.slang", "vsMain", ShaderStage::Vertex, vs, error) || !build_shader(dev, "flat.slang", "fsAlphaRamp", ShaderStage::Fragment, fs, error)) return false;
    static const VertexAttribute attrs[] = {{0, VertexFormat::Float3, 0, 0, "POSITION", 0}};
    static const VertexBufferLayout layouts[] = {{12, false}};
    GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.fragment = fs.object.get();
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.raster.cull = CullMode::None;
    pd.color_formats[0] = Format::RGBA8Unorm;
    pd.samples = 4;
    pd.alpha_to_coverage = alpha_to_coverage;
    pd.name = "reference-alpha-coverage";
    const PipelineHandle pipe = dev.create_graphics_pipeline(pd);
    if (!pipe.valid()) { error = "create_graphics_pipeline failed"; return false; }
    constexpr std::uint32_t kWidth = 64, kHeight = 8;
    TextureDesc md;
    md.width = kWidth;
    md.height = kHeight;
    md.samples = 4;
    md.format = Format::RGBA8Unorm;
    md.usage = TextureUsage::RenderTarget;
    md.name = "reference-alpha-coverage-samples";
    const TextureHandle samples = dev.create_texture(md);
    // a quad over the whole frame: the only edge is the shader's cutout
    const float verts[] = {-1.0f, -1.0f, 0.5f, 3.0f, -1.0f, 0.5f, -1.0f, 3.0f, 0.5f};
    dev.begin_frame();
    {
        const BufferHandle vb = vertex_buffer(dev, verts);
        Frame f(dev, kWidth, kHeight, false);
        CommandList* cl = dev.create_command_list(QueueType::Graphics, "reference-alpha-coverage");
        cl->begin();
        const TextureBarrier start[] = {{samples, ResourceState::Common, ResourceState::RenderTarget}};
        cl->barrier(start, {});
        f.to_render(cl);
        const float clear[4] = {0, 0, 0, 1};
        RenderPassDesc rp = f.pass(clear);
        rp.colors[0].texture = samples;
        rp.colors[0].resolve = f.color;
        rp.colors[0].store = StoreOp::DontCare;
        cl->begin_render_pass(rp);
        cl->set_pipeline(pipe);
        cl->set_viewport(Viewport{0, 0, static_cast<float>(kWidth), static_cast<float>(kHeight), 0, 1});
        cl->set_scissor(Rect{0, 0, kWidth, kHeight});
        cl->set_vertex_buffer(0, vb, 0);
        const FlatPush push{{1.0f, 1.0f, 1.0f, 1.0f}, {0, 0, 0, 0}};
        cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        cl->draw(3, 1, 0, 0);
        cl->end_render_pass();
        run_graphics(dev, cl, f, out);
        dev.destroy_command_list(cl);
        dev.destroy(vb);
    }
    dev.end_frame();
    dev.wait_idle();
    dev.destroy(samples);
    dev.destroy(pipe);
    return true;
}

namespace {
std::string pixel_text(const std::uint8_t* p) {
    return std::to_string(p[0]) + " " + std::to_string(p[1]) + " " + std::to_string(p[2]) + " " + std::to_string(p[3]);
}
std::string pixel_text(const float* p) {
    char text[96];
    std::snprintf(text, sizeof text, "%.6g %.6g %.6g %.6g", static_cast<double>(p[0]), static_cast<double>(p[1]), static_cast<double>(p[2]), static_cast<double>(p[3]));
    return text;
}
std::string delta_text(double d) {
    char text[32];
    std::snprintf(text, sizeof text, "%.6g", d);
    return text;
}

template <typename T>
bool same_value(T u, T v) {
    if constexpr (std::is_floating_point_v<T>) return u == v || (std::isnan(u) && std::isnan(v));
    else return u == v;
}

template <typename T>
bool not_a_number(T v) {
    if constexpr (std::is_floating_point_v<T>) return std::isnan(v);
    else return false;
}

template <typename T>
std::string describe_rgba_difference(std::span<const T> a, std::span<const T> b, std::uint32_t width) {
    if (a.size() != b.size()) return "the images differ in size: " + std::to_string(a.size()) + " and " + std::to_string(b.size()) + " values";
    const std::size_t pixels = a.size() / 4, w = std::max<std::size_t>(width, 1);
    std::size_t differing = 0, first = pixels, x0 = w, x1 = 0, y0 = pixels, y1 = 0, nan_values = 0;
    double worst = 0;
    for (std::size_t p = 0; p < pixels; ++p) {
        bool same = true;
        for (std::size_t c = 0; c < 4; ++c) {
            const T u = a[p * 4 + c], v = b[p * 4 + c];
            if (same_value(u, v)) continue;
            same = false;
            if (not_a_number(u) || not_a_number(v)) { ++nan_values; continue; }
            worst = std::max(worst, u > v ? static_cast<double>(u) - static_cast<double>(v) : static_cast<double>(v) - static_cast<double>(u));
        }
        if (same) continue;
        ++differing;
        if (first == pixels) first = p;
        x0 = std::min(x0, p % w);
        x1 = std::max(x1, p % w);
        y0 = std::min(y0, p / w);
        y1 = std::max(y1, p / w);
    }
    if (differing == 0) return {};
    return std::to_string(differing) + " of " + std::to_string(pixels) + " pixels differ (x " + std::to_string(x0) + " to " + std::to_string(x1) + ", y " + std::to_string(y0) + " to " + std::to_string(y1) +
           "), worst channel delta " + delta_text(worst) + (nan_values != 0 ? ", " + std::to_string(nan_values) + " values are NaN in one image only" : std::string()) + ", first at (" + std::to_string(first % w) + ", " +
           std::to_string(first / w) + "): " + pixel_text(&a[first * 4]) + " against " + pixel_text(&b[first * 4]);
}

std::string keep_probe_file(std::string_view name, std::uint32_t width, std::size_t pixels, std::string_view extension, std::span<const std::uint8_t> bytes) {
    const std::string dir = probe_failure_directory();
    if (dir.empty()) return {};
    const std::uint32_t w = std::max<std::uint32_t>(width, 1);
    const std::string path = platform::join(dir, std::string(name) + "-" + std::to_string(w) + "x" + std::to_string(pixels / w) + std::string(extension));
    return platform::create_directories(dir) && platform::write_file(path, bytes) ? path : std::string();
}
}  // namespace

std::string probe_failure_directory() {
    std::string dir;
    return platform::get_env("JAGE_PROBE_FAILURE_DIR", dir) ? dir : std::string();
}

std::string keep_probe_frame(std::string_view name, std::span<const std::uint8_t> rgba8, std::uint32_t width) {
    return keep_probe_file(name, width, rgba8.size() / 4, ".rgba8", rgba8);
}

std::string keep_probe_frame(std::string_view name, std::span<const float> rgba32f, std::uint32_t width) {
    return keep_probe_file(name, width, rgba32f.size() / 4, ".rgba32f", std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(rgba32f.data()), rgba32f.size() * sizeof(float)));
}

std::string gpu_error_text(const Device& device) {
    const std::uint64_t errors = device.gpu_errors();
    if (errors == 0) return {};
    return "the GPU dropped work of this process (GPU errors: " + std::to_string(errors) + "; the rhi errors name the command buffers): a runner event, not a render difference";
}

std::string describe_difference(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b, std::uint32_t width) { return describe_rgba_difference(a, b, width); }
std::string describe_difference(std::span<const float> a, std::span<const float> b, std::uint32_t width) { return describe_rgba_difference(a, b, width); }

std::string_view reference_suffix(Backend backend) noexcept {
    if (backend == Backend::Null) return "";
    if (backend == Backend::External) return external_reference_suffix();
    if (backend == Backend::Gles) return shaders::target_info(shaders::Target::GlslEs).reference_suffix;  // the target's graphics name is webgl2's
    const shaders::TargetInfo* info = shaders::target_for_graphics(backend_name(backend));
    return info == nullptr ? std::string_view{} : info->reference_suffix;
}

std::size_t compare_reference(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b, int tolerance) noexcept {
    if (a.size() != b.size()) return a.size() > b.size() ? a.size() : b.size();
    std::size_t diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const int d = static_cast<int>(a[i]) - static_cast<int>(b[i]);
        if (d > tolerance || d < -tolerance) ++diff;
    }
    return diff;
}

std::size_t compare_msaa_reference(std::span<const std::uint8_t> msaa, std::span<const std::uint8_t> one_sample, std::span<const std::uint8_t> ref_msaa,
                                   std::span<const std::uint8_t> ref_one_sample, int tolerance, std::size_t* edges) noexcept {
    if (edges != nullptr) *edges = 0;
    const std::size_t n = msaa.size();
    if (one_sample.size() != n || ref_msaa.size() != n || ref_one_sample.size() != n || n % 4 != 0) return std::max({n, one_sample.size(), ref_msaa.size(), ref_one_sample.size()});
    std::size_t diff = compare_reference(one_sample, ref_one_sample, tolerance);
    for (std::size_t i = 0; i < n; i += 4) {
        if (std::memcmp(&msaa[i], &one_sample[i], 4) != 0 || std::memcmp(&ref_msaa[i], &ref_one_sample[i], 4) != 0) {
            if (edges != nullptr) ++*edges;
            continue;
        }
        diff += compare_reference(msaa.subspan(i, 4), ref_msaa.subspan(i, 4), tolerance);
    }
    return diff;
}

}  // namespace jage::rhi
