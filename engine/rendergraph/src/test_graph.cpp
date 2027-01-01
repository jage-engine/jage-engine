// The test graph, its CLI command and its probe; native backends compare the image with the stored reference.
#include <cstdio>
#include <cstring>
#include <string>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::rendergraph {
namespace {

namespace r = jage::rhi;

struct Shader {
    shaders::CompileResult result;
    std::vector<r::ShaderBinding> bindings;
    std::unique_ptr<r::ShaderObject> object;
};

r::BindingKind kind_of(shaders::BindingKind k) {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return r::BindingKind::Texture;
        case shaders::BindingKind::Sampler: return r::BindingKind::Sampler;
        case shaders::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case shaders::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        default: return r::BindingKind::StorageBuffer;
    }
}

bool build(r::Device& dev, std::string_view file, std::string_view entry, r::ShaderStage stage, Shader& out, std::string& error, std::source_location where = std::source_location::current()) {
    shaders::CompileRequest req;
    req.site = shaders::site_of(where);
    req.source_path = platform::join(platform::join(shaders::engine_library_path(), "rhi"), std::string(file));
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.entry = std::string(entry);
    req.stage = stage == r::ShaderStage::Vertex ? shaders::Stage::Vertex : stage == r::ShaderStage::Fragment ? shaders::Stage::Fragment : shaders::Stage::Compute;
    req.target = r::shader_target(dev);
    out.result = shaders::compile(req);
    if (!out.result.ok) { error = "shader " + std::string(file) + ": " + out.result.diagnostics; return false; }
    for (const shaders::Binding& b : out.result.bindings) out.bindings.push_back(r::ShaderBinding{b.name, kind_of(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    r::ShaderDesc sd;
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

struct FlatPush { float color[4]; float offset[4]; };

r::PipelineHandle flat_pipeline(r::Device& dev, const Shader& vs, const Shader& fs, bool color, bool depth, std::string_view name) {
    static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
    static const r::VertexBufferLayout layouts[] = {{12, false}};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.fragment = color ? fs.object.get() : nullptr;
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.raster.cull = r::CullMode::None;
    pd.color_count = color ? 1 : 0;
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    if (depth) { pd.depth_format = r::Format::D32Float; pd.depth.test = true; pd.depth.write = true; }
    pd.name = name;
    return dev.create_graphics_pipeline(pd);
}

void draw_triangle(PassContext& ctx, r::PipelineHandle pipe, r::BufferHandle vb, const float* color, float offset_x) {
    ctx.list.set_pipeline(pipe);
    ctx.list.set_viewport(r::Viewport{0, 0, 64, 64, 0, 1});
    ctx.list.set_scissor(r::Rect{0, 0, 64, 64});
    ctx.list.set_vertex_buffer(0, vb, 0);
    FlatPush push{};
    std::memcpy(push.color, color, 16);
    push.offset[0] = offset_x;
    ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
    ctx.list.draw(3, 1, 0, 0);
}

}  // namespace

TestGraphResult run_test_graph(r::Device& dev, bool execute) {
    TestGraphResult res;
    const bool native = dev.capabilities().backend != r::Backend::Null;
    Shader vs, fs, cs;
    r::PipelineHandle depth_only, color_depth, color_only;
    r::PipelineHandle compute;
    r::BufferHandle vb;
    std::uint32_t data_slot = 0;
    if (execute && native) {
        if (!build(dev, "flat.slang", "vsMain", r::ShaderStage::Vertex, vs, res.error)) return res;
        if (!build(dev, "flat.slang", "fsMain", r::ShaderStage::Fragment, fs, res.error)) return res;
        if (!build(dev, "compute.slang", "csMain", r::ShaderStage::Compute, cs, res.error)) return res;
        depth_only = flat_pipeline(dev, vs, fs, false, true, "test-graph-depth");
        color_depth = flat_pipeline(dev, vs, fs, true, true, "test-graph-color-depth");
        color_only = flat_pipeline(dev, vs, fs, true, false, "test-graph-color");
        r::ComputePipelineDesc cd;
        cd.compute = cs.object.get();
        cd.name = "test-graph-compute";
        compute = dev.create_compute_pipeline(cd);
        for (const r::ShaderBinding& b : cs.bindings) if (b.name == "gData") data_slot = b.slot;
        const float verts[] = {-0.8f, -0.8f, 0.5f, 0.8f, -0.8f, 0.5f, 0.0f, 0.8f, 0.5f};
        r::BufferDesc bd;
        bd.size = sizeof verts;
        bd.usage = r::BufferUsage::Vertex;
        bd.memory = r::MemoryKind::Upload;
        bd.name = "test-graph-vertices";
        vb = dev.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(verts), sizeof verts));
    }
    // the exported target and its readback
    r::TextureDesc target_desc;
    target_desc.width = target_desc.height = 64;
    target_desc.format = r::Format::RGBA8Unorm;
    target_desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    target_desc.name = "test-graph-target";
    const r::TextureHandle target = dev.create_texture(target_desc);
    r::BufferDesc rb;
    rb.size = 64 * 64 * 4;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "test-graph-readback";
    const r::BufferHandle readback = dev.create_buffer(rb);

    Graph g(dev);
    g.set_gpu_timing(GpuTiming::On);  // the report carries the passes' GPU times
    const int frames = execute ? static_cast<int>(dev.frames_in_flight()) + 1 : 1;  // the last frame reports the first frame's GPU times
    for (int frame = 0; frame < frames; ++frame) {
    dev.begin_frame();
    g.begin();
    r::TextureDesc depth_desc;
    depth_desc.width = depth_desc.height = 64;
    depth_desc.format = r::Format::D32Float;
    depth_desc.usage = r::TextureUsage::DepthStencil | r::TextureUsage::Sampled;
    depth_desc.name = "shadow";
    const TextureId shadow = g.create_texture(depth_desc);
    r::TextureDesc color_desc;
    color_desc.width = color_desc.height = 64;
    color_desc.format = r::Format::RGBA8Unorm;
    color_desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    color_desc.name = "scene-color";
    const TextureId scene_color = g.create_texture(color_desc);
    depth_desc.name = "scene-depth";
    const TextureId scene_depth = g.create_texture(depth_desc);
    r::BufferDesc light_desc;
    light_desc.size = 256;
    light_desc.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    light_desc.memory = r::MemoryKind::Device;
    light_desc.name = "light-data";
    const BufferId light_data = g.create_buffer(light_desc);
    color_desc.name = "lit";
    const TextureId lit = g.create_texture(color_desc);
    color_desc.name = "debug-target";
    const TextureId debug_target = g.create_texture(color_desc);
    depth_desc.name = "post-depth";
    const TextureId post_depth = g.create_texture(depth_desc);  // same desc as shadow, disjoint lifetime: aliased
    const TextureId out = g.import_texture(target, frame == 0 ? r::ResourceState::Common : r::ResourceState::CopySource, "target");

    const float white[4] = {1, 1, 1, 1}, orange[4] = {1, 0.5f, 0, 1}, blue[4] = {0, 0, 1, 1}, green[4] = {0, 1, 0, 1};
    {
        PassDesc p;
        p.name = "shadow";
        p.depth = PassDepth{shadow};
        p.execute = [&](PassContext& ctx) { if (native) draw_triangle(ctx, depth_only, vb, white, 0); };
        (void)g.add_pass(std::move(p));
    }
    {
        PassDesc p;
        p.name = "color";
        p.colors = {PassAttachment{scene_color, {}}};
        p.depth = PassDepth{scene_depth};
        p.reads = {ResourceUse{shadow, Access::ShaderRead}};
        p.execute = [&](PassContext& ctx) { if (native) draw_triangle(ctx, color_depth, vb, orange, 0); };
        (void)g.add_pass(std::move(p));
    }
    {
        PassDesc p;
        p.name = "light-cull";
        p.queue = r::QueueType::Compute;
        p.reads = {ResourceUse{scene_depth, Access::ShaderRead}};
        p.writes = {ResourceUse{light_data, Access::ShaderWrite}};
        p.execute = [&](PassContext& ctx) {
            if (!native) return;
            ctx.list.set_pipeline(compute);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, data_slot, ctx.buffer(light_data), 0);
            const std::uint32_t push[4] = {64, r::kInvalidBindless, 0, 0};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            ctx.list.dispatch(1, 1, 1);
        };
        (void)g.add_pass(std::move(p));
    }
    {
        PassDesc p;
        p.name = "lighting";
        p.colors = {PassAttachment{lit, {}}};
        p.reads = {ResourceUse{scene_color, Access::ShaderRead}, ResourceUse{light_data, Access::ShaderRead}};
        p.execute = [&](PassContext& ctx) { if (native) draw_triangle(ctx, color_only, vb, blue, 0.2f); };
        (void)g.add_pass(std::move(p));
    }
    {
        PassDesc p;
        p.name = "debug";
        p.colors = {PassAttachment{debug_target, {}}};
        p.reads = {ResourceUse{lit, Access::ShaderRead}};
        p.execute = [&](PassContext& ctx) { if (native) draw_triangle(ctx, color_only, vb, white, 0); };
        (void)g.add_pass(std::move(p));  // nobody reads debug-target: culled
    }
    {
        PassDesc p;
        p.name = "post";
        PassAttachment a{out, {}};
        a.clear[0] = a.clear[1] = a.clear[2] = 0.1f;
        p.colors = {a};
        p.depth = PassDepth{post_depth};
        p.reads = {ResourceUse{lit, Access::ShaderRead}};
        p.execute = [&](PassContext& ctx) { if (native) draw_triangle(ctx, color_depth, vb, green, -0.2f); };
        (void)g.add_pass(std::move(p));
    }
    g.export_resource(out, r::ResourceState::CopySource);
    res.compiled = g.compile();
    if (!res.compiled || !execute) { res.data = g.frame_data(); dev.end_frame(); break; }
    g.execute();
    res.data = g.frame_data();  // after execute: carries the resolved GPU times
    if (frame + 1 < frames) { dev.end_frame(); continue; }
    {
        r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "test-graph-readback");
        if (cl == nullptr) { res.error = "the device could not create the readback command list"; dev.end_frame(); break; }
        cl->begin();
        r::TextureRegion all;
        cl->copy_texture_to_buffer(target, all, readback, 0, 64 * 4);
        cl->end();
        r::CommandList* lists[] = {cl};
        const std::uint64_t fence = dev.submit(r::QueueType::Graphics, lists);
        dev.wait(r::QueueType::Graphics, fence);
        res.image.resize(64 * 64 * 4);
        const void* p = dev.map(readback);
        if (p != nullptr) std::memcpy(res.image.data(), p, res.image.size());
        dev.unmap(readback);
        dev.destroy_command_list(cl);
    }
    dev.end_frame();
    }
    dev.wait_idle();
    g.release();
    dev.destroy(target);
    dev.destroy(readback);
    if (vb.valid()) dev.destroy(vb);
    if (depth_only.valid()) dev.destroy(depth_only);
    if (color_depth.valid()) dev.destroy(color_depth);
    if (color_only.valid()) dev.destroy(color_only);
    if (compute.valid()) dev.destroy(compute);
    return res;
}

namespace {

std::string reference_dir() {
    std::string env;
    if (platform::get_env("JAGE_GRAPH_REFERENCE_DIR", env)) return env;
    const std::string exe = platform::executable_directory();
    for (const char* rel : {"../../engine/rendergraph/tests/ref", "../../../engine/rendergraph/tests/ref"}) {
        const std::string n = platform::normalize(platform::join(exe, rel));
        if (platform::is_directory(n)) return n;
    }
    return platform::normalize(platform::join(exe, "../../engine/rendergraph/tests/ref"));
}

int cmd_graph_test(std::span<const std::string_view> args) {
    r::DeviceDesc dd;
    dd.validation = true;
    bool write = false, json = false;
    std::string dir = reference_dir();
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--write") write = true;
        else if (args[i] == "--json") json = true;
        else if (args[i] == "--dir" && i + 1 < args.size()) dir = std::string(args[++i]);
        else if (args[i] == "--backend" && i + 1 < args.size()) {
            dd.prefer_native = false;
            if (!r::parse_backend(args[++i], dd.backend)) { std::printf("unknown backend\n"); return 2; }
        }
    }
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr) { std::printf("no device\n"); return 1; }
    const TestGraphResult res = run_test_graph(*dev, true);
    if (!res.compiled) { std::printf("compile failed: %s\n", res.error.c_str()); return 1; }
    if (json) { std::printf("%s\n", core::json::write(res.data.to_json()).c_str()); }
    else {
        std::printf("passes %zu (culled %u), transient %u on %u physical, barriers %u, batches %zu\n", res.data.passes.size(), res.data.culled_count, res.data.transient_count, res.data.physical_count, res.data.barrier_count, res.data.batches.size());
        for (const PassStats& p : res.data.passes) std::printf("  %-10s %s batch %u wave %u barriers %u%s gpu %.3f ms\n", p.name.c_str(), p.queue == r::QueueType::Compute ? "compute " : "graphics", p.batch, p.wave, p.barriers, p.culled ? " (culled)" : "", static_cast<double>(p.gpu_ns) / 1e6);
    }
    if (dev->capabilities().backend == r::Backend::Null) { std::printf("null backend: no image comparison\n"); return 0; }
    const std::string file = platform::join(dir, "graph.rgba");
    if (write) {
        if (!platform::create_directories(dir) || !platform::write_file(file, res.image)) { std::printf("cannot write %s\n", file.c_str()); return 1; }
        std::printf("wrote %s\n", file.c_str());
        return 0;
    }
    std::vector<std::uint8_t> ref;
    if (!platform::read_file(file, ref)) { std::printf("no reference at %s (run jage graph-test --write)\n", file.c_str()); return 1; }
    const std::size_t diff = r::compare_reference(res.image, ref, 1);
    std::printf("%s: %zu bytes differ\n", diff == 0 ? "ok" : "FAIL", diff);
    return diff == 0 ? 0 : 1;
}

bool probe_test_graph() {
    const std::string file = platform::join(reference_dir(), "graph.rgba");
    if (!platform::exists(file)) return core::probe_lacks("the stored picture graph.rgba", "there is no file " + file);
    const auto fail = [](const std::string& what) {
        core::emit(core::Severity::Error, "rendergraph", "test-graph: " + what);
        return false;
    };
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr) return fail("no device was made");
    const TestGraphResult res = run_test_graph(*dev, true);
    if (!res.compiled) return fail("the graph did not compile: " + res.error);
    // 7 transients declared, debug-target culled -> 6 alive, post-depth aliases shadow -> 5 physical
    if (res.data.culled_count != 1 || res.data.transient_count != 6 || res.data.physical_count != 5 || res.data.batches.size() != 3)
        return fail("culled " + std::to_string(res.data.culled_count) + ", transient " + std::to_string(res.data.transient_count) + " on " + std::to_string(res.data.physical_count) + " physical, batches " +
                    std::to_string(res.data.batches.size()) + ", expected 1, 6 on 5 and 3");
    if (dev->capabilities().backend == r::Backend::Null) return true;
    std::vector<std::uint8_t> ref;
    if (!platform::read_file(file, ref)) return fail("cannot read " + file);
    if (const std::size_t differ = r::compare_reference(res.image, ref, 1); differ != 0) return fail(std::to_string(differ) + " bytes of the picture differ from graph.rgba");
    return true;
}

}  // namespace
}  // namespace jage::rendergraph

JAGE_COMMAND("graph-test", "rendergraph", "compile and execute the test graph, print the frame data and compare the image", "[--backend <b>] [--write] [--dir <ref dir>] [--json]", &jage::rendergraph::cmd_graph_test, None,
             {.values = "backend", .paths = "dir", .flags = "write json"});
JAGE_TEST_SCENE_PROBE("test-graph", "rendergraph", &jage::rendergraph::probe_test_graph);
