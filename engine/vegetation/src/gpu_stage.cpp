#include <algorithm>
#include <cstring>

#include "gpu_stage.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/shader_code.hpp"

namespace jage::vegetation::gpu {
namespace r = rhi;

namespace {

r::BindingKind binding_kind(shaders::BindingKind k) {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return r::BindingKind::Texture;
        case shaders::BindingKind::Sampler: return r::BindingKind::Sampler;
        case shaders::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case shaders::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        default: return r::BindingKind::StorageBuffer;
    }
}

shaders::CompileRequest request(const r::Device& dev, std::uint32_t kernel) {
    shaders::CompileRequest req;
    req.source_path = platform::join(platform::join(shaders::engine_library_path(), "renderer"), kernel_file(kernel));
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "renderer"));
    req.entry = kKernelNames[kernel];
    req.stage = shaders::Stage::Compute;
    req.target = r::shader_target(dev);
    req.site = "vegetation/gpu_stage.cpp";
    return req;
}

r::BufferHandle buffer(r::Device& dev, std::uint64_t bytes, std::uint32_t usage, r::MemoryKind memory, std::string_view name, std::span<const std::uint8_t> data = {}) {
    r::BufferDesc bd;
    bd.size = std::max<std::uint64_t>(bytes, 256);
    bd.usage = usage;
    bd.memory = memory;
    bd.name = name;
    std::vector<std::uint8_t> padded;
    if (!data.empty() && data.size() < bd.size) { padded.assign(data.begin(), data.end()); padded.resize(static_cast<std::size_t>(bd.size), 0); data = padded; }
    return dev.create_buffer(bd, data);
}
std::span<const std::uint8_t> bytes_of(std::span<const std::uint32_t> w) { return {reinterpret_cast<const std::uint8_t*>(w.data()), w.size() * 4}; }

// One dispatch on its own list, waited for; `out` read back from the work buffer (the hash) or the arena (the grow).
bool run(r::Device& dev, Kernels& k, Kernel which, const Buffers& b, std::uint32_t groups, r::BufferHandle result, std::uint64_t bytes, std::vector<std::uint8_t>& out, std::string& error) {
    const r::BufferHandle readback = buffer(dev, bytes, r::BufferUsage::CopyDest, r::MemoryKind::Readback, "vegetation-readback");
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "vegetation-stage-check");
    cl->begin();
    cl->begin_compute_pass(r::ComputePassDesc{});
    dispatch(*cl, k, which, b, groups);
    cl->end_compute_pass();
    const r::BufferBarrier to_copy[] = {{result, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    cl->barrier({}, to_copy);
    cl->copy_buffer(result, 0, readback, 0, bytes);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    const void* mapped = dev.map(readback);
    out.assign(static_cast<std::size_t>(bytes), 0);
    if (mapped != nullptr) std::memcpy(out.data(), mapped, out.size());
    dev.unmap(readback);
    dev.destroy_command_list(cl);
    dev.destroy(readback);
    if (mapped == nullptr) { error = "the vegetation stage's check did not read back"; return false; }
    if (const std::string gpu = r::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}

}  // namespace

Kernels::~Kernels() {
    if (device == nullptr) return;
    for (One& o : k) if (o.pipeline.valid()) device->destroy(o.pipeline);
}

bool capable(const r::Capabilities& caps) noexcept {
    return renderer::gpu_cull_capable(caps) && caps.indirect_draws && (caps.draw_count || caps.base_instance);
}

bool build(r::Device& dev, Kernels& kernels, std::string& error) {
    if (kernels.built) return kernels.ready;
    kernels.built = true;
    kernels.device = &dev;
    if (!capable(dev.capabilities())) { error = "the device's compute writes no buffers that draws read"; return false; }
    for (std::uint32_t i = 0; i < kKernelCount; ++i) {
        Kernels::One& o = kernels.k[i];
        o.result = shaders::compile(request(dev, i));
        if (!o.result.ok) { error = std::string(kernel_file(i)) + " " + kKernelNames[i] + ": " + o.result.diagnostics; return false; }
        for (const shaders::Binding& b : o.result.bindings) o.bindings.push_back(r::ShaderBinding{b.name, binding_kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
        r::ShaderDesc sd;
        sd.stage = r::ShaderStage::Compute;
        sd.code = o.result.code;
        sd.entry = shaders::entry_function_name(kKernelNames[i]);
        sd.bindings = o.bindings;
        if (o.result.threadgroup.size() == 3) for (std::size_t a = 0; a < 3; ++a) sd.threadgroup[a] = o.result.threadgroup[a];
        sd.code_hash = o.result.key;
        sd.name = kKernelNames[i];
        o.object = dev.create_shader(sd);
        if (o.object == nullptr) { error = std::string("create_shader failed for ") + kKernelNames[i]; return false; }
        r::ComputePipelineDesc cd;
        cd.compute = o.object.get();
        cd.name = kKernelNames[i];
        o.pipeline = dev.create_compute_pipeline(cd);
        if (!o.pipeline.valid()) { error = std::string(kKernelNames[i]) + ": no pipeline"; return false; }
    }
    kernels.ready = true;
    return true;
}

void dispatch(r::CommandList& list, const Kernels& kernels, Kernel kernel, const Buffers& b, std::uint32_t groups, r::BufferHandle args, std::uint64_t at) {
    if ((groups == 0 && !args.valid()) || !kernels.ready) return;
    const Kernels::One& o = kernels.k[kernel];
    list.set_pipeline(o.pipeline);
    for (const r::ShaderBinding& s : o.bindings) {
        const r::BufferHandle h = s.name == "gVegGrow" ? b.grow : s.name == "gVegCells" ? b.cells : s.name == "gVegArena" ? b.arena : s.name == "gVegPass" ? b.pass
                                 : s.name == "gVegClass" ? b.classes : s.name == "gVegWork" ? b.work : s.name == "gVegRecords" ? b.records
                                 : s.name == "gOccBuckets" ? b.pass : s.name == "gOccArgs" ? b.work : s.name == "gOccFrame" ? b.frame
                                 : s.name == "gOccPyramid" ? b.pyramid : r::BufferHandle{};
        if (h.valid()) list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot, h, 0);
        else if (s.name == "gCamera" && b.camera.valid()) list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot, b.camera, 0);
    }
    if (args.valid()) list.dispatch_indirect(args, at);
    else list.dispatch(groups, 1, 1);
}

void census(renderer::Renderer& rnd) {
    if (!capable(rnd.device().capabilities())) return;
    for (std::uint32_t i = 0; i < kKernelCount; ++i) (void)rnd.ask_shader(kernel_file(i), kKernelNames[i], r::ShaderStage::Compute);
}

bool probe_on_device(r::Device& dev, std::span<const std::array<std::uint32_t, 4>> entries, std::vector<std::uint32_t>& out, std::string& error, const CullFrame* frame) {
    Kernels k;
    if (!build(dev, k, error)) return false;
    std::vector<std::uint32_t> words(kGrowHead + entries.size() * 4, 0);
    words[0] = static_cast<std::uint32_t>(entries.size());
    if (frame) {
        const auto data = frame_words(*frame);
        words[kGrowTable] = static_cast<std::uint32_t>(words.size());
        words.insert(words.end(), data.begin(), data.end());
    }
    words[kGrowWords] = static_cast<std::uint32_t>(words.size());
    words[kGrowOut] = static_cast<std::uint32_t>(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) std::copy(entries[i].begin(), entries[i].end(), words.begin() + static_cast<std::ptrdiff_t>(kGrowHead + i * 4));
    Buffers b;
    b.grow = buffer(dev, words.size() * 4, r::BufferUsage::Storage, r::MemoryKind::Upload, "vegetation-hash-in", bytes_of(words));
    b.work = buffer(dev, entries.size() * 4, r::BufferUsage::Storage | r::BufferUsage::CopySource, r::MemoryKind::Device, "vegetation-hash-out");
    std::vector<std::uint8_t> back;
    const bool ok = run(dev, k, kHash, b, static_cast<std::uint32_t>((entries.size() + 63) / 64), b.work, entries.size() * 4, back, error);
    dev.destroy(b.grow);
    dev.destroy(b.work);
    if (!ok) return false;
    out.assign(entries.size(), 0);
    std::memcpy(out.data(), back.data(), out.size() * 4);
    return true;
}

bool grow_on_device(r::Device& dev, const TableBuffer& table, const Ground& ground, std::span<const std::uint32_t> pages, std::uint32_t quads, GrowBlock at, std::vector<Record>& out, std::string& error) {
    Kernels k;
    if (!build(dev, k, error)) return false;
    const std::uint32_t max_places = table.words.size() > 2 ? table.words[2] : 0u, blocks = blocks_per_axis(quads) * blocks_per_axis(quads);
    if (max_places == 0 || pages.size() < static_cast<std::size_t>(blocks) * kBlockCells) { error = "no places or fewer cells than the chunk's pages"; return false; }
    // the slot arrays as the terrain uploads them: code (x, z) at texel (x + 1, z + 1) high byte first, the surface map in array layers
    const std::uint32_t side = quads + 3, qside = quads + 2;
    std::vector<std::uint8_t> codes(static_cast<std::size_t>(side) * side * 2), surface(static_cast<std::size_t>(qside) * qside);
    for (std::uint32_t z = 0; z < side; ++z)
        for (std::uint32_t x = 0; x < side; ++x) {
            const std::uint32_t c = ground.code(static_cast<std::int32_t>(x) - 1, static_cast<std::int32_t>(z) - 1);
            codes[(static_cast<std::size_t>(z) * side + x) * 2] = static_cast<std::uint8_t>(c >> 8);
            codes[(static_cast<std::size_t>(z) * side + x) * 2 + 1] = static_cast<std::uint8_t>(c & 0xFFu);
        }
    for (std::uint32_t z = 0; z < qside; ++z)
        for (std::uint32_t x = 0; x < qside; ++x) surface[static_cast<std::size_t>(z) * qside + x] = static_cast<std::uint8_t>(ground.quad(static_cast<std::int32_t>(x) - 1, static_cast<std::int32_t>(z) - 1));
    r::TextureDesc td;
    td.type = r::TextureType::Texture2DArray;
    td.format = r::Format::RG8Unorm;
    td.width = td.height = side;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.residency = r::BindlessResidency::Global;
    td.upload_state = r::ResourceState::ShaderRead;
    td.name = "vegetation-check-codes";
    const r::TextureHandle code_tex = dev.create_texture(td, codes);
    td.format = r::Format::R8Unorm;
    td.width = td.height = qside;
    td.name = "vegetation-check-surface";
    const r::TextureHandle surface_tex = dev.create_texture(td, surface);
    if (!code_tex.valid() || !surface_tex.valid()) { error = "the check's slot arrays were not made"; return false; }
    std::vector<std::uint32_t> words(kGrowHead, 0);
    words[kGrowBlocks] = blocks;
    words[kGrowQuads] = quads;
    words[kGrowPlaces] = max_places;
    words[kGrowCodes] = dev.bindless_alias(dev.bindless_index(code_tex), r::kBindlessGlobalWindow);
    words[kGrowSurface] = dev.bindless_alias(dev.bindless_index(surface_tex), r::kBindlessGlobalWindow);
    words[kGrowTable] = static_cast<std::uint32_t>(words.size());
    words.insert(words.end(), table.words.begin(), table.words.end());
    words[kGrowBlockAt] = static_cast<std::uint32_t>(words.size());
    for (std::uint32_t b = 0; b < blocks; ++b) words.insert(words.end(), {b, at.slot, b, static_cast<std::uint32_t>(at.chunk_x), static_cast<std::uint32_t>(at.chunk_z), 0u, 0u, 0u});
    const std::uint64_t records = static_cast<std::uint64_t>(blocks) * kBlockCells * max_places;
    words[kGrowWords] = static_cast<std::uint32_t>(words.size());
    words[kGrowArena] = static_cast<std::uint32_t>(records);
    words[kGrowCells] = static_cast<std::uint32_t>(pages.size() * (at.slot + 1));
    words[kGrowPages] = blocks;
    // the cells at the slot's place in a buffer of slots, as the stage holds them
    std::vector<std::uint32_t> cells(static_cast<std::size_t>(at.slot) * pages.size(), 0);
    cells.insert(cells.end(), pages.begin(), pages.end());
    Buffers b;
    b.grow = buffer(dev, words.size() * 4, r::BufferUsage::Storage, r::MemoryKind::Upload, "vegetation-check-grow", bytes_of(words));
    b.cells = buffer(dev, cells.size() * 4, r::BufferUsage::Storage, r::MemoryKind::Upload, "vegetation-check-cells", bytes_of(cells));
    b.arena = buffer(dev, records * sizeof(Record), r::BufferUsage::Storage | r::BufferUsage::CopySource, r::MemoryKind::Device, "vegetation-check-arena");
    std::vector<std::uint8_t> back;
    const bool ok = run(dev, k, kGrow, b, blocks * 4, b.arena, records * sizeof(Record), back, error);
    for (const r::BufferHandle h : {b.grow, b.cells, b.arena}) dev.destroy(h);
    dev.destroy(code_tex);
    dev.destroy(surface_tex);
    if (!ok) return false;
    out.assign(static_cast<std::size_t>(records), Record{});
    std::memcpy(out.data(), back.data(), out.size() * sizeof(Record));
    return true;
}

}  // namespace jage::vegetation::gpu
