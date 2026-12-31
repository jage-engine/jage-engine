#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::terrain::test {
namespace r = jage::rhi;
// rhi/ordering.slang's slow producer: a fragment stage that burns `loops` iterations into a 4 x 4 target
struct SlowProducer {
    std::unique_ptr<r::ShaderObject> vs, fs;
    r::PipelineHandle pipeline;
    r::BufferHandle triangle;
    r::TextureHandle target;
};
inline std::unique_ptr<r::ShaderObject> ordering_stage(r::Device& dev, const char* entry, r::ShaderStage stage) {
    const std::string lib = jage::platform::join(jage::shaders::engine_library_path(), "rhi");
    jage::shaders::CompileRequest req;
    req.source_path = jage::platform::join(lib, "ordering.slang");
    req.search_paths.push_back(lib);
    req.entry = entry;
    req.stage = stage == r::ShaderStage::Vertex ? jage::shaders::Stage::Vertex : jage::shaders::Stage::Fragment;
    req.target = r::shader_target(dev);
    const jage::shaders::CompileResult res = jage::shaders::compile(req);
    if (!res.ok) { std::printf("    ordering.slang %s: %s\n", entry, res.diagnostics.c_str()); return nullptr; }
    std::vector<r::ShaderBinding> bindings;
    // the slow stages read the push block alone: gData is the file's compute entry's
    for (const jage::shaders::Binding& b : res.bindings)
        if (b.kind == jage::shaders::BindingKind::ConstantBuffer || b.kind == jage::shaders::BindingKind::PushConstant)
            bindings.push_back(r::ShaderBinding{b.name, b.kind == jage::shaders::BindingKind::ConstantBuffer ? r::BindingKind::ConstantBuffer : r::BindingKind::PushConstants, b.set, b.slot, b.size, b.writable, b.texture});
    r::ShaderDesc sd;
    sd.stage = stage;
    sd.code = res.code;
    sd.entry = entry;
    sd.bindings = bindings;
    sd.code_hash = res.key;
    sd.name = "ordering.slang";
    return dev.create_shader(sd);
}
inline bool make_slow_producer(r::Device& dev, SlowProducer& out) {
    out.vs = ordering_stage(dev, "vsSlow", r::ShaderStage::Vertex);
    out.fs = ordering_stage(dev, "fsSlow", r::ShaderStage::Fragment);
    if (out.vs == nullptr || out.fs == nullptr) return false;
    static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
    static const r::VertexBufferLayout layouts[] = {{12, false}};
    r::GraphicsPipelineDesc pd;
    pd.vertex = out.vs.get();
    pd.fragment = out.fs.get();
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.raster.cull = r::CullMode::None;
    pd.color_count = 1;
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.name = "terrain-slow-producer";
    out.pipeline = dev.create_graphics_pipeline(pd);
    const float triangle[] = {-1.0f, -1.0f, 0.5f, 3.0f, -1.0f, 0.5f, -1.0f, 3.0f, 0.5f};
    r::BufferDesc vbd;
    vbd.size = sizeof triangle;
    vbd.usage = r::BufferUsage::Vertex;
    vbd.memory = r::MemoryKind::Upload;
    vbd.name = "terrain-slow-triangle";
    out.triangle = dev.create_buffer(vbd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(triangle), sizeof triangle));
    r::TextureDesc td;
    td.width = td.height = 4;
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::RenderTarget;
    td.name = "terrain-slow-target";
    out.target = dev.create_texture(td);
    return out.pipeline.valid() && out.triangle.valid() && out.target.valid();
}
inline void record_slow_producer(const SlowProducer& sp, r::CommandList& cl, std::uint32_t loops) {
    const float limit = 1e30f, decay = 0.9999999f;
    std::uint32_t push[8] = {loops, 1, 0, 0, 0, 0, 0, 0};
    std::memcpy(&push[3], &limit, 4);
    std::memcpy(&push[4], &decay, 4);
    const r::TextureBarrier to_draw[] = {{sp.target, r::ResourceState::Undefined, r::ResourceState::RenderTarget}};
    cl.barrier(to_draw, {});
    r::RenderPassDesc rp;
    rp.name = "terrain-slow-producer";
    rp.color_count = 1;
    rp.colors[0].texture = sp.target;
    cl.begin_render_pass(rp);
    cl.set_pipeline(sp.pipeline);
    cl.set_viewport(r::Viewport{0, 0, 4, 4, 0, 1});
    cl.set_scissor(r::Rect{0, 0, 4, 4});
    cl.set_vertex_buffer(0, sp.triangle, 0);
    cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
    cl.draw(3, 1, 0, 0);
    cl.end_render_pass();
}
}  // namespace jage::terrain::test
