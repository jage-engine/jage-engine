#if defined(_WIN32)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#endif

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "common/device_base.hpp"
#if defined(JAGE_RHI_VULKAN)
#include "../src/vulkan/device_vulkan.hpp"
#endif

namespace r = jage::rhi;
namespace p = jage::platform;
namespace sh = jage::shaders;

namespace {

// The suite's device description with its platform validation layer: the build's native one, or the Vulkan device on a build that has it.
r::DeviceDesc storage_desc() {
    r::DeviceDesc dd;
    dd.validation = true;
    if (jage::test::forced_gles_class() != r::DeviceClass::None) {
        dd.backend = r::Backend::Gles;  // the forced GL class's device
        dd.prefer_native = false;
        return dd;
    }
#if defined(JAGE_RHI_VULKAN)
    dd.backend = r::Backend::Vulkan;
    dd.prefer_native = false;
#endif
    return dd;
}

// The suite's device; none under a forced GL class, whose storage textures rhi.gles checks (compute and stores on gl31).
std::unique_ptr<r::Device> storage_suite_device() {
    if (jage::test::not_under_forced_gles("storage textures", "rhi.gles checks the GL classes' storage textures")) return nullptr;
    return jage::test::create_native_device(storage_desc(), "storage textures");
}

r::BindingKind kind_of(sh::BindingKind k) {
    switch (k) {
        case sh::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case sh::BindingKind::Texture: return r::BindingKind::Texture;
        case sh::BindingKind::Sampler: return r::BindingKind::Sampler;
        case sh::BindingKind::StorageBuffer: return r::BindingKind::StorageBuffer;
        case sh::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case sh::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        case sh::BindingKind::Unknown: break;
    }
    return r::BindingKind::StorageBuffer;
}

struct Stage {
    sh::CompileResult result;
    std::vector<r::ShaderBinding> bindings;
    std::unique_ptr<r::ShaderObject> object;
    [[nodiscard]] std::uint32_t slot(std::string_view name) const {
        for (const r::ShaderBinding& b : bindings) if (b.name == name) return b.slot;
        return 0xFFFFFFFFu;
    }
};

bool compile(r::Device& dev, const char* file, const char* entry, r::ShaderStage stage, Stage& out) {
    const std::string lib = p::join(sh::engine_library_path(), "rhi");
    sh::CompileRequest req;
    req.source_path = p::join(lib, file);
    req.search_paths.push_back(lib);
    req.entry = entry;
    req.stage = stage == r::ShaderStage::Vertex ? sh::Stage::Vertex : stage == r::ShaderStage::Fragment ? sh::Stage::Fragment : sh::Stage::Compute;
    req.target = r::shader_target(dev);
    out.result = sh::compile(req);
    if (!out.result.ok) { std::printf("    %s %s: %s\n", file, entry, out.result.diagnostics.c_str()); return false; }
    for (const sh::Binding& b : out.result.bindings) out.bindings.push_back(r::ShaderBinding{b.name, kind_of(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    r::ShaderDesc sd;
    sd.stage = stage;
    sd.code = out.result.code;
    sd.entry = entry;
    sd.bindings = out.bindings;
    if (out.result.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) sd.threadgroup[i] = out.result.threadgroup[static_cast<std::size_t>(i)];
    sd.code_hash = out.result.key;
    sd.name = file;
    out.object = dev.create_shader(sd);
    return out.object != nullptr;
}

r::PipelineHandle compute_pipeline(r::Device& dev, const Stage& s, const char* name) {
    r::ComputePipelineDesc cd;
    cd.compute = s.object.get();
    cd.name = name;
    return dev.create_compute_pipeline(cd);
}

template <typename T>
void push(r::CommandList& cl, const T& value) { cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&value), sizeof value)); }

void submit_and_wait(r::Device& dev, r::CommandList* cl) {
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
}

// One mip and layer of a texture read back tightly packed (the list has it in CopySource).
std::vector<std::uint8_t> read_back(r::Device& dev, r::TextureHandle t, std::uint32_t mip, std::uint32_t layer, std::uint32_t z_slices = 1) {
    const r::TextureDesc d = dev.texture_desc(t);
    const std::uint32_t w = std::max(1u, d.width >> mip), h = std::max(1u, d.height >> mip), bpp = r::format_bytes_per_block(d.format);
    const std::uint32_t pitch = r::texture_copy_pitch(w * bpp);
    r::BufferDesc bd;
    bd.size = static_cast<std::uint64_t>(pitch) * h * z_slices;
    bd.usage = r::BufferUsage::CopyDest;
    bd.memory = r::MemoryKind::Readback;
    bd.name = "storage-readback";
    const r::BufferHandle buf = dev.create_buffer(bd);
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "storage-readback");
    cl->begin();
    for (std::uint32_t z = 0; z < z_slices; ++z) {
        r::TextureRegion region;
        region.mip = mip;
        region.layer = layer;
        region.z = z;
        region.width = w;
        region.height = h;
        cl->copy_texture_to_buffer(t, region, buf, static_cast<std::uint64_t>(pitch) * h * z, pitch);
    }
    cl->end();
    submit_and_wait(dev, cl);
    std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * bpp * h * z_slices);
    const auto* src = static_cast<const std::uint8_t*>(dev.map(buf));
    for (std::uint32_t row = 0; row < h * z_slices; ++row) std::memcpy(out.data() + static_cast<std::size_t>(row) * w * bpp, src + static_cast<std::size_t>(row) * pitch, static_cast<std::size_t>(w) * bpp);
    dev.unmap(buf);
    dev.destroy_command_list(cl);
    dev.destroy(buf);
    return out;
}

// Uploads tightly packed texels into one mip (and slice range) of a texture in CopyDest.
void upload(r::Device& dev, r::CommandList* cl, r::TextureHandle t, std::uint32_t mip, std::uint32_t layer, std::span<const std::uint8_t> texels, std::uint32_t z_slices, std::vector<r::BufferHandle>& keep) {
    const r::TextureDesc d = dev.texture_desc(t);
    const std::uint32_t w = std::max(1u, d.width >> mip), h = std::max(1u, d.height >> mip), bpp = r::format_bytes_per_block(d.format);
    const std::uint32_t pitch = r::texture_copy_pitch(w * bpp);
    r::BufferDesc bd;
    bd.size = static_cast<std::uint64_t>(pitch) * h * z_slices;
    bd.usage = r::BufferUsage::CopySource;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "storage-upload";
    const r::BufferHandle buf = dev.create_buffer(bd);
    auto* dst = static_cast<std::uint8_t*>(dev.map(buf));
    for (std::uint32_t row = 0; row < h * z_slices; ++row) std::memcpy(dst + static_cast<std::size_t>(row) * pitch, texels.data() + static_cast<std::size_t>(row) * w * bpp, static_cast<std::size_t>(w) * bpp);
    dev.unmap(buf);
    for (std::uint32_t z = 0; z < z_slices; ++z) {
        r::TextureRegion region;
        region.mip = mip;
        region.layer = layer;
        region.z = z;
        region.width = w;
        region.height = h;
        cl->copy_buffer_to_texture(buf, static_cast<std::uint64_t>(pitch) * h * z, pitch, t, region);
    }
    keep.push_back(buf);
}

std::uint16_t to_half(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t sign = (x >> 16) & 0x8000u;
    const int exp = static_cast<int>((x >> 23) & 0xFF) - 127 + 15;
    if (exp <= 0) return static_cast<std::uint16_t>(sign);
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10) | ((x >> 13) & 0x3FFu));
}
float from_half(std::uint16_t h) {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16, exp = (h >> 10) & 0x1Fu, mant = h & 0x3FFu;
    const std::uint32_t x = exp == 0 ? sign : sign | ((exp - 15 + 127) << 23) | (mant << 13);
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}

}  // namespace

// A 16 x 16 RGBA16Float texture with five mips: mip 0 uploaded, each further mip written in one compute pass from the mip before, read through a
// parameter texture view of that mip while the next is a storage view; one mip's barrier moves only that mip (per-subresource states).
JAGE_TEST(reference, storage_a_mip_chain_is_written_mip_by_mip_in_one_compute_pass) {
    std::unique_ptr<r::Device> dev = storage_suite_device();
    if (!dev) return;
    JAGE_CHECK(dev->capabilities().storage_textures);
    JAGE_CHECK(dev->supports_format(r::Format::RGBA16Float, r::TextureUsage::Storage));
    Stage cs;
    JAGE_CHECK(compile(*dev, "storage_mip.slang", "csDown", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    const r::PipelineHandle pipe = compute_pipeline(*dev, cs, "storage-mip");
    constexpr std::uint32_t kSize = 16, kMips = 5;
    r::TextureDesc td;
    td.format = r::Format::RGBA16Float;
    td.width = td.height = kSize;
    td.mips = kMips;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "storage-mips";
    const r::TextureHandle tex = dev->create_texture(td);
    JAGE_CHECK(tex.valid());
    std::vector<float> level(kSize * kSize * 4);
    for (std::uint32_t i = 0; i < kSize * kSize; ++i) for (std::uint32_t c = 0; c < 4; ++c) level[i * 4 + c] = static_cast<float>((i * 7 + c * 3) % 64);
    std::vector<std::uint8_t> bytes(level.size() * 2);
    for (std::size_t i = 0; i < level.size(); ++i) { const std::uint16_t hv = to_half(level[i]); std::memcpy(bytes.data() + i * 2, &hv, 2); }
    std::vector<r::BufferHandle> keep;
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "storage-mips");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{tex, r::ResourceState::Common, r::ResourceState::CopyDest, r::TextureRange{0, 1}}};
    cl->barrier(to_copy, {});
    upload(*dev, cl, tex, 0, 0, bytes, 1, keep);
    const r::TextureBarrier to_read[] = {{tex, r::ResourceState::CopyDest, r::ResourceState::ShaderRead, r::TextureRange{0, 1}}, {tex, r::ResourceState::Common, r::ResourceState::ShaderWrite, r::TextureRange{1, 1}}};
    cl->barrier(to_read, {});
    r::ComputePassDesc cp;
    cp.name = "storage-mips";
    cl->begin_compute_pass(cp);
    cl->set_pipeline(pipe);
    for (std::uint32_t m = 1; m < kMips; ++m) {
        if (m > 1) {
            const r::TextureBarrier next[] = {{tex, r::ResourceState::ShaderWrite, r::ResourceState::ShaderRead, r::TextureRange{m - 1, 1}}, {tex, r::ResourceState::Common, r::ResourceState::ShaderWrite, r::TextureRange{m, 1}}};
            cl->barrier(next, {});
        }
        const std::uint32_t w = kSize >> m;
        const std::uint32_t pc[4] = {w, w, 0, 0};
        push(*cl, pc);
        cl->set_parameter_texture(r::BindingKind::Texture, cs.slot("gSrc"), tex, r::TextureRange{m - 1, 1});
        cl->set_parameter_texture(r::BindingKind::StorageTexture, cs.slot("gDst"), tex, r::TextureRange{m, 1});
        cl->dispatch((w + 7) / 8, (w + 7) / 8, 1);
    }
    cl->end_compute_pass();
    const r::TextureBarrier to_copy_out[] = {{tex, r::ResourceState::ShaderRead, r::ResourceState::CopySource, r::TextureRange{0, kMips - 1}}, {tex, r::ResourceState::ShaderWrite, r::ResourceState::CopySource, r::TextureRange{kMips - 1, 1}}};
    cl->barrier(to_copy_out, {});
    cl->end();
    submit_and_wait(*dev, cl);
    std::uint32_t wrong = 0;
    for (std::uint32_t m = 1; m < kMips; ++m) {
        const std::uint32_t w = kSize >> m, pw = w * 2;
        std::vector<float> next(w * w * 4);
        for (std::uint32_t y = 0; y < w; ++y)
            for (std::uint32_t x = 0; x < w; ++x)
                for (std::uint32_t c = 0; c < 4; ++c) {
                    const auto at = [&](std::uint32_t xx, std::uint32_t yy) { return level[(yy * pw + xx) * 4 + c]; };
                    next[(y * w + x) * 4 + c] = from_half(to_half((at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1)) * 0.25f));
                }
        const std::vector<std::uint8_t> got = read_back(*dev, tex, m, 0);
        for (std::size_t i = 0; i < next.size(); ++i) {
            std::uint16_t hv;
            std::memcpy(&hv, got.data() + i * 2, 2);
            if (std::fabs(from_half(hv) - next[i]) > 0.0625f) ++wrong;
        }
        level = next;
    }
    std::printf("    %u mips written, %u values off\n", kMips - 1, wrong);
    JAGE_CHECK(wrong == 0);
    // the recording cost of a bind: the first of a range makes its view, the rest find it (printed, never checked)
    r::CommandList* timed = dev->create_command_list(r::QueueType::Graphics, "storage-bind-cost");
    timed->begin();
    timed->begin_compute_pass(cp);
    timed->set_pipeline(pipe);
    constexpr std::uint32_t kBinds = 20000;
    const std::uint32_t src_slot = cs.slot("gSrc"), dst_slot = cs.slot("gDst");
    const auto t0 = std::chrono::steady_clock::now();
    timed->set_parameter_texture(r::BindingKind::Texture, src_slot, tex, r::TextureRange{1, 2});
    const auto t1 = std::chrono::steady_clock::now();
    for (std::uint32_t i = 0; i < kBinds; ++i) timed->set_parameter_texture(r::BindingKind::StorageTexture, dst_slot, tex, r::TextureRange{1 + (i & 3u), 1});
    const auto t2 = std::chrono::steady_clock::now();
    for (std::uint32_t i = 0; i < kBinds; ++i) timed->set_parameter_texture(r::BindingKind::Texture, src_slot, tex, r::TextureRange{});
    const auto t3 = std::chrono::steady_clock::now();
    timed->end_compute_pass();
    timed->end();
    submit_and_wait(*dev, timed);
    dev->destroy_command_list(timed);
    std::printf("    bind cost: %.1f us the first bind of a range, %.1f ns a bind of one mip, %.1f ns of the whole texture\n", std::chrono::duration<double, std::micro>(t1 - t0).count(),
                std::chrono::duration<double, std::nano>(t2 - t1).count() / kBinds, std::chrono::duration<double, std::nano>(t3 - t2).count() / kBinds);
    for (r::BufferHandle b : keep) dev->destroy(b);
    dev->destroy(tex);
    dev->destroy(pipe);
    dev->destroy_command_list(cl);
    dev->wait_idle();
}

// A push shorter than the pipeline's reflected block is refused by the backend (the CPU struct must cover what the target's block holds).
JAGE_TEST(reference, storage_a_push_shorter_than_the_pipelines_push_block_is_refused) {
    std::unique_ptr<r::Device> dev = storage_suite_device();
    if (!dev) return;
    Stage cs;
    JAGE_CHECK(compile(*dev, "storage_mip.slang", "csDown", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    JAGE_CHECK(r::push_block_bytes(cs.bindings) == 16);
    const r::PipelineHandle pipe = compute_pipeline(*dev, cs, "storage-push");
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "storage-push");
    cl->begin();
    r::ComputePassDesc cp;
    cp.name = "storage-push";
    cl->begin_compute_pass(cp);
    cl->set_pipeline(pipe);
    const jage::test::ValidationMessagesExpected expected;
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    const std::uint32_t pc[4] = {1, 1, 0, 0};
    push(*cl, pc);
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors);
    cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(pc), 12));
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
    cl->end_compute_pass();
    cl->end();
    submit_and_wait(*dev, cl);
    dev->destroy_command_list(cl);
    dev->destroy(pipe);
}

// A 3D R32Float texture of 8 x 8 x 8 with four levels, each written whole from the one before (a froxel or noise volume's chain).
JAGE_TEST(reference, storage_a_volume_level_is_written_whole) {
    std::unique_ptr<r::Device> dev = storage_suite_device();
    if (!dev) return;
    Stage cs;
    JAGE_CHECK(compile(*dev, "storage_volume.slang", "csDown", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    const r::PipelineHandle pipe = compute_pipeline(*dev, cs, "storage-volume");
    constexpr std::uint32_t kSize = 8, kMips = 4;
    r::TextureDesc td;
    td.type = r::TextureType::Texture3D;
    td.format = r::Format::R32Float;
    td.width = td.height = td.depth = kSize;
    td.mips = kMips;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "storage-volume";
    const r::TextureHandle tex = dev->create_texture(td);
    std::vector<float> level(kSize * kSize * kSize);
    for (std::uint32_t i = 0; i < level.size(); ++i) level[i] = static_cast<float>((i * 13) % 97);
    std::vector<r::BufferHandle> keep;
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "storage-volume");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{tex, r::ResourceState::Common, r::ResourceState::CopyDest, r::TextureRange{0, 1}}};
    cl->barrier(to_copy, {});
    upload(*dev, cl, tex, 0, 0, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(level.data()), level.size() * 4), kSize, keep);
    const r::TextureBarrier first[] = {{tex, r::ResourceState::CopyDest, r::ResourceState::ShaderRead, r::TextureRange{0, 1}}};
    cl->barrier(first, {});
    for (std::uint32_t m = 1; m < kMips; ++m) {
        const r::TextureBarrier to_write[] = {{tex, r::ResourceState::Common, r::ResourceState::ShaderWrite, r::TextureRange{m, 1}}};
        cl->barrier(to_write, {});
        r::ComputePassDesc cp;
        cp.name = "storage-volume";
        cl->begin_compute_pass(cp);
        cl->set_pipeline(pipe);
        const std::uint32_t s = kSize >> m;
        const std::uint32_t pc[4] = {s, 0, 0, 0};
        push(*cl, pc);
        cl->set_parameter_texture(r::BindingKind::Texture, cs.slot("gSrc"), tex, r::TextureRange{m - 1, 1});
        cl->set_parameter_texture(r::BindingKind::StorageTexture, cs.slot("gDst"), tex, r::TextureRange{m, 1});
        cl->dispatch((s + 3) / 4, (s + 3) / 4, (s + 3) / 4);
        cl->end_compute_pass();
        const r::TextureBarrier to_read[] = {{tex, r::ResourceState::ShaderWrite, r::ResourceState::ShaderRead, r::TextureRange{m, 1}}};
        cl->barrier(to_read, {});
    }
    const r::TextureBarrier to_copy_out[] = {{tex, r::ResourceState::ShaderRead, r::ResourceState::CopySource}};
    cl->barrier(to_copy_out, {});
    cl->end();
    submit_and_wait(*dev, cl);
    std::uint32_t wrong = 0;
    for (std::uint32_t m = 1; m < kMips; ++m) {
        const std::uint32_t s = kSize >> m, ps = s * 2;
        std::vector<float> next(s * s * s);
        for (std::uint32_t z = 0; z < s; ++z)
            for (std::uint32_t y = 0; y < s; ++y)
                for (std::uint32_t x = 0; x < s; ++x) {
                    float sum = 0;
                    for (std::uint32_t k = 0; k < 8; ++k) sum += level[((2 * z + (k >> 2)) * ps + 2 * y + ((k >> 1) & 1)) * ps + 2 * x + (k & 1)];
                    next[(z * s + y) * s + x] = sum * 0.125f;
                }
        const std::vector<std::uint8_t> got = read_back(*dev, tex, m, 0, s);
        for (std::size_t i = 0; i < next.size(); ++i) {
            float v;
            std::memcpy(&v, got.data() + i * 4, 4);
            if (std::fabs(v - next[i]) > 1e-4f) ++wrong;
        }
        level = next;
    }
    std::printf("    %u levels written, %u values off\n", kMips - 1, wrong);
    JAGE_CHECK(wrong == 0);
    for (r::BufferHandle b : keep) dev->destroy(b);
    dev->destroy(tex);
    dev->destroy(pipe);
    dev->destroy_command_list(cl);
    dev->wait_idle();
}

// Read-write storage of R32Float, the format every backend reads and writes: two passes add 1.5 and 2.25 to what the upload holds.
JAGE_TEST(reference, storage_a_read_write_view_reads_what_the_pass_before_wrote) {
    std::unique_ptr<r::Device> dev = storage_suite_device();
    if (!dev) return;
    JAGE_CHECK(dev->supports_format(r::Format::R32Float, r::TextureUsage::Storage | r::TextureUsage::StorageRead));
    Stage cs;
    JAGE_CHECK(compile(*dev, "storage_rw.slang", "csAdd", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    const r::PipelineHandle pipe = compute_pipeline(*dev, cs, "storage-rw");
    constexpr std::uint32_t kSize = 8;
    r::TextureDesc td;
    td.format = r::Format::R32Float;
    td.width = td.height = kSize;
    td.usage = r::TextureUsage::Storage | r::TextureUsage::StorageRead | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "storage-rw";
    const r::TextureHandle tex = dev->create_texture(td);
    std::vector<float> start(kSize * kSize);
    for (std::uint32_t i = 0; i < start.size(); ++i) start[i] = static_cast<float>(i);
    std::vector<r::BufferHandle> keep;
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "storage-rw");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{tex, r::ResourceState::Common, r::ResourceState::CopyDest}};
    cl->barrier(to_copy, {});
    upload(*dev, cl, tex, 0, 0, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(start.data()), start.size() * 4), 1, keep);
    const r::TextureBarrier to_write[] = {{tex, r::ResourceState::CopyDest, r::ResourceState::ShaderWrite}};
    cl->barrier(to_write, {});
    for (const float add : {1.5f, 2.25f}) {
        r::ComputePassDesc cp;
        cp.name = "storage-rw";
        cl->begin_compute_pass(cp);
        cl->set_pipeline(pipe);
        struct { std::uint32_t size; float add; std::uint32_t pad[2]; } pc{kSize, add, {0, 0}};
        push(*cl, pc);
        cl->set_parameter_texture(r::BindingKind::StorageTexture, cs.slot("gAcc"), tex, r::TextureRange{0, 1});
        cl->dispatch(1, 1, 1);
        cl->end_compute_pass();
        const r::TextureBarrier order[] = {{tex, r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite}};
        cl->barrier(order, {});
    }
    const r::TextureBarrier to_copy_out[] = {{tex, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    cl->barrier(to_copy_out, {});
    cl->end();
    submit_and_wait(*dev, cl);
    const std::vector<std::uint8_t> got = read_back(*dev, tex, 0, 0);
    std::uint32_t wrong = 0;
    for (std::uint32_t i = 0; i < start.size(); ++i) {
        float v;
        std::memcpy(&v, got.data() + i * 4, 4);
        if (v != start[i] + 3.75f) ++wrong;
    }
    JAGE_CHECK(wrong == 0);
    for (r::BufferHandle b : keep) dev->destroy(b);
    dev->destroy(tex);
    dev->destroy(pipe);
    dev->destroy_command_list(cl);
    dev->wait_idle();
}

namespace {
// Binds `wrong` where the pipeline declares `slot`, twice and again after another set_pipeline, dispatching each time, then `right`: one error, one dispatch.
void check_refused_kind(r::Device& dev, const Stage& cs, r::BindingKind kind, std::string_view slot, const r::TextureDesc& wrong, const r::TextureDesc& right, const r::TextureDesc* written,
                        std::span<const std::uint32_t> words, std::initializer_list<std::string_view> named) {
    const std::string pipeline = "kind-of-" + std::string(wrong.name);
    const r::PipelineHandle pipe = compute_pipeline(dev, cs, pipeline.c_str());
    const r::TextureHandle bad = dev.create_texture(wrong), good = dev.create_texture(right), dst = written != nullptr ? dev.create_texture(*written) : r::TextureHandle{};
    JAGE_CHECK(pipe.valid() && bad.valid() && good.valid() && (written == nullptr || dst.valid()));
    const std::uint64_t before = dev.frame_stats().dispatches;
    std::string text;
    std::uint64_t first = 0, again = 0, later = 0;
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "texture-kinds");
    cl->begin();
    const r::TextureBarrier in[] = {{good, r::ResourceState::Common, kind == r::BindingKind::StorageTexture ? r::ResourceState::ShaderWrite : r::ResourceState::ShaderRead}};
    cl->barrier(in, {});
    if (dst.valid()) {
        const r::TextureBarrier out[] = {{dst, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
        cl->barrier(out, {});
    }
    r::ComputePassDesc cp;
    cp.name = "texture-kinds";
    cl->begin_compute_pass(cp);
    {
        const jage::test::RhiErrors errors;
        const std::uint64_t start = jage::core::diagnostic_counts().error;
        for (int round = 0; round < 2; ++round) {
            cl->set_pipeline(pipe);
            cl->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words.data()), words.size_bytes()));
            if (dst.valid()) cl->set_parameter_texture(r::BindingKind::StorageTexture, cs.slot("gDst"), dst, r::TextureRange{});
            cl->set_parameter_texture(kind, cs.slot(slot), bad, r::TextureRange{});
            if (round == 0) first = jage::core::diagnostic_counts().error - start;
            cl->set_parameter_texture(kind, cs.slot(slot), bad, r::TextureRange{});
            cl->dispatch(1, 1, 1);
        }
        again = jage::core::diagnostic_counts().error - start;
        cl->set_parameter_texture(kind, cs.slot(slot), good, r::TextureRange{});
        cl->dispatch(1, 1, 1);
        later = jage::core::diagnostic_counts().error - start;
        text = errors.text();
    }
    cl->end_compute_pass();
    cl->end();
    submit_and_wait(dev, cl);
    const std::uint64_t ran = dev.frame_stats().dispatches - before;
    bool says = text.find("the pipeline " + pipeline + " ") != std::string::npos && text.find("slot " + std::to_string(cs.slot(slot)) + " (" + std::string(slot) + ")") != std::string::npos &&
                text.find("the texture " + std::string(wrong.name) + " ") != std::string::npos;
    for (const std::string_view part : named) says = says && text.find(part) != std::string::npos;
    std::printf("    %s, %s: %llu error at the first bind, %llu after four, %llu with a texture that fits, %llu of 3 dispatches ran\n%s", std::string(r::backend_name(dev.capabilities().backend)).c_str(),
                pipeline.c_str(), static_cast<unsigned long long>(first), static_cast<unsigned long long>(again), static_cast<unsigned long long>(later), static_cast<unsigned long long>(ran), text.c_str());
    JAGE_CHECK(first == 1 && again == 1 && later == 1 && ran == 1);
    JAGE_CHECK(says);
    dev.destroy_command_list(cl);
    for (const r::TextureHandle t : {bad, good, dst}) if (t.valid()) dev.destroy(t);
    dev.destroy(pipe);
    dev.wait_idle();
}
}  // namespace

// A texture of another shape or value type than the shader declares: one error with the pipeline, the slot and both kinds, its dispatches skipped,
// without the validation option too; a 2D or 3D description with layers and a 2D one with depth are no textures.
JAGE_TEST(reference, storage_a_texture_of_another_kind_than_the_shader_declares_is_named_and_its_dispatches_skipped) {
    r::DeviceDesc none;
    none.backend = r::Backend::Null;
    none.prefer_native = false;
    std::unique_ptr<r::Device> devices[2] = {r::create_device(none), storage_suite_device()};
    for (std::unique_ptr<r::Device>& dev : devices) {
        if (!dev) continue;
        Stage volume, layers;
        JAGE_CHECK(compile(*dev, "storage_volume.slang", "csDown", r::ShaderStage::Compute, volume));
        JAGE_CHECK(compile(*dev, "storage_layers.slang", "csLayers", r::ShaderStage::Compute, layers));
        if (volume.object == nullptr || layers.object == nullptr) continue;
        r::TextureDesc fits;
        fits.type = r::TextureType::Texture3D;
        fits.format = r::Format::R32Float;
        fits.width = fits.height = fits.depth = 4;
        fits.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage;
        fits.name = "fitting";
        r::TextureDesc half = fits;
        half.width = half.height = half.depth = 2;
        half.name = "written";
        r::TextureDesc flat = fits;
        flat.type = r::TextureType::Texture2D;
        flat.depth = 1;
        flat.name = "flat";
        r::TextureDesc array = flat;
        array.type = r::TextureType::Texture2DArray;
        array.layers = 2;
        array.name = "layered";
        r::TextureDesc cube = flat;
        cube.type = r::TextureType::TextureCube;
        cube.name = "cube";
        r::TextureDesc integers = fits;
        integers.format = r::Format::R32Uint;
        integers.name = "integers";
        const std::uint32_t size[4] = {2, 0, 0, 0};
        const std::string_view floats = " (gSrc) as a 3D texture of floats, the texture ";
        check_refused_kind(*dev, volume, r::BindingKind::Texture, "gSrc", flat, fits, &half, size, {"reads slot ", floats, "binds as a 2D texture of floats (r32-float)"});
        check_refused_kind(*dev, volume, r::BindingKind::Texture, "gSrc", array, fits, &half, size, {"reads slot ", floats, "binds as a 2D array texture of floats"});
        check_refused_kind(*dev, volume, r::BindingKind::Texture, "gSrc", cube, fits, &half, size, {"reads slot ", floats, "binds as a cube texture of floats"});
        check_refused_kind(*dev, volume, r::BindingKind::Texture, "gSrc", integers, fits, &half, size, {"reads slot ", floats, "binds as a 3D texture of unsigned integers (r32-uint)"});
        if ((dev->capabilities().sample_counts & 4u) != 0) {
            r::TextureDesc samples = flat;
            samples.format = r::Format::RGBA8Unorm;
            samples.samples = 4;
            samples.usage = r::TextureUsage::Sampled | r::TextureUsage::RenderTarget;
            samples.name = "samples";
            check_refused_kind(*dev, volume, r::BindingKind::Texture, "gSrc", samples, fits, &half, size, {"reads slot ", floats, "binds as a multisampled 2D texture of floats"});
        }
        // the plain 2D texture where the shader has an array
        r::TextureDesc bytes = array;
        bytes.format = r::Format::RGBA8Uint;
        bytes.name = "fitting-layers";
        r::TextureDesc plain = bytes;
        plain.type = r::TextureType::Texture2D;
        plain.layers = 1;
        plain.name = "plain";
        const std::uint32_t range[4] = {4, 1, 0, 0};
        check_refused_kind(*dev, layers, r::BindingKind::StorageTexture, "gLayers", plain, bytes, nullptr, range,
                           {"writes slot ", " (gLayers) as a 2D array texture of unsigned integers, the texture ", "binds as a 2D texture of unsigned integers (rgba8-uint)"});
        const jage::test::RhiErrors errors;
        plain.layers = 4;
        plain.name = "layers-without-an-array";
        r::TextureDesc deep = flat;
        deep.depth = 4;
        deep.name = "depth-without-a-volume";
        const r::TextureHandle dropped = dev->create_texture(plain), sliced = dev->create_texture(deep);
        JAGE_CHECK(!dropped.valid() && !sliced.valid());
        const std::string refusals = errors.text();
        plain.type = r::TextureType::Texture2DArray;
        r::TextureDesc stacked = fits;
        stacked.layers = 2;
        stacked.name = "layers-in-a-volume";
        const r::TextureHandle made = dev->create_texture(plain), piled = dev->create_texture(stacked);
        JAGE_CHECK(made.valid() && !piled.valid());
        std::printf("%s", errors.text().c_str());
        JAGE_CHECK(errors.text().find("create_texture layers-in-a-volume: a 3D texture has one layer, the description asks for 2") != std::string::npos);
        if (made.valid()) dev->destroy(made);
        JAGE_CHECK(refusals.find("create_texture layers-without-an-array: a 2D texture has one layer, the description asks for 4; layers need TextureType::Texture2DArray") != std::string::npos);
        JAGE_CHECK(refusals.find("create_texture depth-without-a-volume: only a 3D texture has depth, the description asks for 4 slices") != std::string::npos);
    }
}

// Layers 1 and 2 of a four-layer RGBA8Uint array, and faces 1 and 2 of a cube, written through one storage view of that range; the rest keep their upload.
JAGE_TEST(reference, storage_a_layer_range_of_an_array_is_written_and_the_rest_kept) {
    std::unique_ptr<r::Device> dev = storage_suite_device();
    if (!dev) return;
    JAGE_CHECK(dev->supports_format(r::Format::RGBA8Uint, r::TextureUsage::Storage | r::TextureUsage::Sampled));
    Stage cs;
    JAGE_CHECK(compile(*dev, "storage_layers.slang", "csLayers", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    const r::PipelineHandle pipe = compute_pipeline(*dev, cs, "storage-layers");
    for (const r::TextureType type : {r::TextureType::Texture2DArray, r::TextureType::TextureCube}) {
        const std::uint32_t layers = type == r::TextureType::TextureCube ? 6 : 4;
        r::TextureDesc td;
        td.type = type;
        td.format = r::Format::RGBA8Uint;
        td.width = td.height = 4;
        td.layers = type == r::TextureType::TextureCube ? 1 : 4;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = type == r::TextureType::TextureCube ? "storage-cube" : "storage-layers";
        const r::TextureHandle tex = dev->create_texture(td);
        JAGE_CHECK(tex.valid());
        const std::vector<std::uint8_t> marker(4 * 4 * 4, 7);
        std::vector<r::BufferHandle> keep;
        r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "storage-layers");
        cl->begin();
        const r::TextureBarrier to_copy[] = {{tex, r::ResourceState::Common, r::ResourceState::CopyDest}};
        cl->barrier(to_copy, {});
        for (std::uint32_t l = 0; l < layers; ++l) upload(*dev, cl, tex, 0, l, marker, 1, keep);
        const r::TextureBarrier to_write[] = {{tex, r::ResourceState::CopyDest, r::ResourceState::ShaderWrite, r::TextureRange{0, 1, 1, 2}}};
        cl->barrier(to_write, {});
        r::ComputePassDesc cp;
        cp.name = "storage-layers";
        cl->begin_compute_pass(cp);
        cl->set_pipeline(pipe);
        const std::uint32_t pc[4] = {4, 2, 1, 0};
        push(*cl, pc);
        cl->set_parameter_texture(r::BindingKind::StorageTexture, cs.slot("gLayers"), tex, r::TextureRange{0, 1, 1, 2});
        cl->dispatch(1, 1, 2);
        cl->end_compute_pass();
        const r::TextureBarrier to_copy_out[] = {{tex, r::ResourceState::ShaderWrite, r::ResourceState::CopySource, r::TextureRange{0, 1, 1, 2}},
                                                 {tex, r::ResourceState::CopyDest, r::ResourceState::CopySource, r::TextureRange{0, 1, 0, 1}},
                                                 {tex, r::ResourceState::CopyDest, r::ResourceState::CopySource, r::TextureRange{0, 1, 3, layers - 3}}};
        cl->barrier(to_copy_out, {});
        cl->end();
        submit_and_wait(*dev, cl);
        std::uint32_t wrong = 0;
        for (std::uint32_t l = 0; l < layers; ++l) {
            const std::vector<std::uint8_t> got = read_back(*dev, tex, 0, l);
            for (std::uint32_t i = 0; i < 16; ++i) {
                const bool written = l == 1 || l == 2;
                const std::uint32_t v = l * 16 + i;
                const std::uint8_t want[4] = {written ? static_cast<std::uint8_t>(v) : std::uint8_t{7}, written ? static_cast<std::uint8_t>(v + 1) : std::uint8_t{7}, written ? static_cast<std::uint8_t>(v + 2) : std::uint8_t{7}, written ? std::uint8_t{255} : std::uint8_t{7}};
                if (got.size() < (i + 1) * 4 || std::memcmp(got.data() + i * 4, want, 4) != 0) ++wrong;
            }
        }
        std::printf("    %s: %u texels off\n", type == r::TextureType::TextureCube ? "cube faces" : "array layers", wrong);
        JAGE_CHECK(wrong == 0);
        for (r::BufferHandle b : keep) dev->destroy(b);
        dev->destroy(tex);
        dev->destroy_command_list(cl);
    }
    dev->destroy(pipe);
    dev->wait_idle();
}

// R16Unorm and RGBA8Uint: uploaded, read by a shader (R16Unorm sampled bindlessly, RGBA8Uint through a parameter texture), read back byte for byte;
// and a D32Float target cleared to 0.25 read through its bindless depth view.
JAGE_TEST(reference, storage_new_formats_and_a_depth_view_read_back_what_was_written) {
    std::unique_ptr<r::Device> dev = storage_suite_device();
    if (!dev) return;
    JAGE_CHECK(dev->supports_format(r::Format::R16Unorm, r::TextureUsage::Sampled | r::TextureUsage::CopyDest));
    JAGE_CHECK(dev->supports_format(r::Format::RGBA8Uint, r::TextureUsage::Sampled | r::TextureUsage::CopyDest));
    Stage cs;
    JAGE_CHECK(compile(*dev, "storage_read.slang", "csRead", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    const r::PipelineHandle pipe = compute_pipeline(*dev, cs, "storage-read");
    constexpr std::uint32_t kSize = 4;
    r::TextureDesc hd;
    hd.format = r::Format::R16Unorm;
    hd.width = hd.height = kSize;
    hd.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    hd.name = "storage-r16";
    const r::TextureHandle heights = dev->create_texture(hd);
    r::TextureDesc ud = hd;
    ud.format = r::Format::RGBA8Uint;
    ud.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    ud.name = "storage-rgba8uint";
    const r::TextureHandle uints = dev->create_texture(ud);
    r::TextureDesc dd;
    dd.format = r::Format::D32Float;
    dd.width = dd.height = kSize;
    dd.usage = r::TextureUsage::DepthStencil | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    dd.name = "storage-depth";
    const r::TextureHandle depth = dev->create_texture(dd);
    JAGE_CHECK(heights.valid() && uints.valid() && depth.valid());
    std::vector<std::uint8_t> h16(kSize * kSize * 2), u8(kSize * kSize * 4);
    for (std::uint32_t i = 0; i < kSize * kSize; ++i) { const std::uint16_t v = static_cast<std::uint16_t>(i * 4097u + 3u); std::memcpy(h16.data() + i * 2, &v, 2); }
    for (std::uint32_t i = 0; i < u8.size(); ++i) u8[i] = static_cast<std::uint8_t>(i * 5 + 200);
    r::BufferDesc ob;
    ob.size = kSize * kSize * 16;
    ob.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    ob.name = "storage-read-out";
    const r::BufferHandle out = dev->create_buffer(ob);
    ob.usage = r::BufferUsage::CopyDest;
    ob.memory = r::MemoryKind::Readback;
    ob.name = "storage-read-back";
    const r::BufferHandle back = dev->create_buffer(ob);
    std::vector<r::BufferHandle> keep;
    std::vector<float> results[3];
    const r::TextureHandle sources[3] = {heights, uints, depth};
    for (std::uint32_t mode = 0; mode < 3; ++mode) {
        r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "storage-read");
        cl->begin();
        if (mode == 0) {
            const r::TextureBarrier b[] = {{heights, r::ResourceState::Common, r::ResourceState::CopyDest}, {uints, r::ResourceState::Common, r::ResourceState::CopyDest}};
            cl->barrier(b, {});
            upload(*dev, cl, heights, 0, 0, h16, 1, keep);
            upload(*dev, cl, uints, 0, 0, u8, 1, keep);
            const r::TextureBarrier rd[] = {{heights, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}, {uints, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}};
            cl->barrier(rd, {});
            const r::TextureBarrier dt[] = {{depth, r::ResourceState::Undefined, r::ResourceState::DepthWrite}};
            cl->barrier(dt, {});
            r::RenderPassDesc rp;
            rp.name = "storage-depth-clear";
            rp.depth.texture = depth;
            rp.depth.clear_depth = 0.25f;
            cl->begin_render_pass(rp);
            cl->end_render_pass();
            const r::TextureBarrier dr[] = {{depth, r::ResourceState::DepthWrite, r::ResourceState::ShaderRead}};
            cl->barrier(dr, {});
        }
        const r::BufferBarrier to_write[] = {{out, mode == 0 ? r::ResourceState::Common : r::ResourceState::CopySource, r::ResourceState::ShaderWrite}};
        cl->barrier({}, to_write);
        r::ComputePassDesc cp;
        cp.name = "storage-read";
        const r::TextureHandle reads[] = {sources[mode == 1 ? 0 : mode]};
        cl->use_resources(reads, {});
        cl->begin_compute_pass(cp);
        cl->set_pipeline(pipe);
        const std::uint32_t pc[4] = {kSize, kSize, dev->bindless_index(sources[mode == 1 ? 0 : mode]), mode == 1 ? 1u : 0u};
        push(*cl, pc);
        cl->set_parameter_texture(r::BindingKind::Texture, cs.slot("gUint"), uints, r::TextureRange{});
        cl->set_parameter_buffer(r::BindingKind::StorageBuffer, cs.slot("gOut"), out, 0);
        cl->dispatch(1, 1, 1);
        cl->end_compute_pass();
        const r::BufferBarrier to_copy[] = {{out, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
        cl->barrier({}, to_copy);
        cl->copy_buffer(out, 0, back, 0, ob.size);
        cl->end();
        submit_and_wait(*dev, cl);
        results[mode].resize(kSize * kSize * 4);
        std::memcpy(results[mode].data(), dev->map(back), ob.size);
        dev->unmap(back);
        dev->destroy_command_list(cl);
    }
    std::uint32_t wrong_r16 = 0, wrong_uint = 0, wrong_depth = 0;
    for (std::uint32_t i = 0; i < kSize * kSize; ++i) {
        const float want = static_cast<float>(i * 4097u + 3u) / 65535.0f;
        if (std::fabs(results[0][i * 4] - want) > 1.0f / 131070.0f) ++wrong_r16;
        for (std::uint32_t c = 0; c < 4; ++c) if (results[1][i * 4 + c] != static_cast<float>(u8[i * 4 + c])) ++wrong_uint;
        if (results[2][i * 4] != 0.25f) ++wrong_depth;
    }
    std::printf("    r16-unorm %u off, rgba8-uint %u off, d32 view %u off (first %.6f)\n", wrong_r16, wrong_uint, wrong_depth, static_cast<double>(results[2][0]));
    JAGE_CHECK(wrong_r16 == 0 && wrong_uint == 0 && wrong_depth == 0);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "storage-read-copy");
    cl->begin();
    const r::TextureBarrier to_copy_out[] = {{heights, r::ResourceState::ShaderRead, r::ResourceState::CopySource}, {uints, r::ResourceState::ShaderRead, r::ResourceState::CopySource}};
    cl->barrier(to_copy_out, {});
    cl->end();
    submit_and_wait(*dev, cl);
    JAGE_CHECK(read_back(*dev, heights, 0, 0) == h16);
    JAGE_CHECK(read_back(*dev, uints, 0, 0) == u8);
    for (r::BufferHandle b : keep) dev->destroy(b);
    dev->destroy(heights);
    dev->destroy(uints);
    dev->destroy(depth);
    dev->destroy(out);
    dev->destroy(back);
    dev->destroy(pipe);
    dev->destroy_command_list(cl);
    dev->wait_idle();
}

// The four depths of a pixel resolve to the farthest: a pixel half covered by the near quad keeps the depth behind it.
namespace {
void check_depth_resolve(bool minimum) {
    std::unique_ptr<r::Device> dev = storage_suite_device();
    if (!dev) return;
    const bool resolves = (minimum ? dev->capabilities().depth_resolve_min : dev->capabilities().depth_resolve_farthest) && r::supported_samples(dev->capabilities(), 4) == 4;
    if (dev->capabilities().backend == r::Backend::Metal) JAGE_CHECK(resolves);
    if (!resolves) {
        const bool d3d12 = dev->capabilities().backend == r::Backend::D3D12;
        std::printf("    %s\n", d3d12 ? "has no depth resolve on D3D12: the culling prepass gathers its samples, which renderer.occlusiongpu draws" : "the device resolves no depth to its farthest sample");
        return;
    }
    Stage vs, cs;
    JAGE_CHECK(compile(*dev, "flat.slang", "vsMain", r::ShaderStage::Vertex, vs) && compile(*dev, "storage_read.slang", "csRead", r::ShaderStage::Compute, cs));
    if (vs.object == nullptr || cs.object == nullptr) return;
    const r::PipelineHandle read = compute_pipeline(*dev, cs, "depth-resolve-read");
    static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
    static const r::VertexBufferLayout layouts[] = {{12, false}};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.raster.cull = r::CullMode::None;
    pd.color_count = 0;
    pd.depth_format = r::Format::D32Float;
    pd.depth.test = pd.depth.write = true;
    pd.depth.compare = r::CompareOp::LessEqual;
    pd.samples = 4;
    pd.name = "depth-resolve";
    const r::PipelineHandle draw = dev->create_graphics_pipeline(pd);
    constexpr std::uint32_t kSize = 4;
    // the near quad ends in the middle of the third column
    constexpr float kEdge = 0.25f;
    const float verts[] = {-1, -1, 0.75f, 3, -1, 0.75f, -1, 3, 0.75f, -1, -1, 0.25f, kEdge, -1, 0.25f, kEdge, 1, 0.25f, -1, -1, 0.25f, kEdge, 1, 0.25f, -1, 1, 0.25f};
    r::BufferDesc vd;
    vd.size = sizeof verts;
    vd.usage = r::BufferUsage::Vertex;
    vd.memory = r::MemoryKind::Upload;
    vd.name = "depth-resolve-vertices";
    const r::BufferHandle vb = dev->create_buffer(vd);
    std::memcpy(dev->map(vb), verts, sizeof verts);
    dev->unmap(vb);
    r::TextureDesc dd;
    dd.format = r::Format::D32Float;
    dd.width = dd.height = kSize;
    dd.samples = 4;
    dd.usage = r::TextureUsage::DepthStencil;
    dd.name = "depth-resolve-samples";
    const r::TextureHandle samples = dev->create_texture(dd);
    dd.samples = 1;
    dd.usage = r::TextureUsage::DepthStencil | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    dd.name = "depth-resolve-farthest";
    const r::TextureHandle farthest = dev->create_texture(dd);
    r::TextureDesc ud;
    ud.format = r::Format::RGBA8Uint;
    ud.width = ud.height = kSize;
    ud.usage = r::TextureUsage::Sampled;
    ud.name = "depth-resolve-unused";
    const r::TextureHandle uints = dev->create_texture(ud);
    r::BufferDesc ob;
    ob.size = kSize * kSize * 16;
    ob.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    ob.name = "depth-resolve-out";
    const r::BufferHandle out = dev->create_buffer(ob);
    ob.usage = r::BufferUsage::CopyDest;
    ob.memory = r::MemoryKind::Readback;
    ob.name = "depth-resolve-back";
    const r::BufferHandle back = dev->create_buffer(ob);
    JAGE_CHECK(read.valid() && draw.valid() && samples.valid() && farthest.valid() && uints.valid() && out.valid() && back.valid());
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "depth-resolve");
    cl->begin();
    const r::TextureBarrier start[] = {{samples, r::ResourceState::Undefined, r::ResourceState::DepthWrite}, {farthest, r::ResourceState::Undefined, r::ResourceState::DepthWrite},
                                       {uints, r::ResourceState::Common, r::ResourceState::ShaderRead}};
    cl->barrier(start, {});
    r::RenderPassDesc rp;
    rp.name = "depth-resolve";
    rp.depth.texture = samples;
    rp.depth.store = r::StoreOp::DontCare;
    rp.depth.resolve = farthest;
    rp.depth.resolve_mode = minimum ? r::DepthResolve::Minimum : r::DepthResolve::Farthest;
    cl->begin_render_pass(rp);
    cl->set_pipeline(draw);
    cl->set_viewport(r::Viewport{0, 0, kSize, kSize, 0, 1});
    cl->set_scissor(r::Rect{0, 0, kSize, kSize});
    cl->set_vertex_buffer(0, vb, 0);
    const std::uint32_t flat[8] = {};
    push(*cl, flat);
    cl->draw(9, 1, 0, 0);
    cl->end_render_pass();
    const r::TextureBarrier readable[] = {{farthest, r::ResourceState::DepthWrite, r::ResourceState::ShaderRead}};
    const r::BufferBarrier to_write[] = {{out, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
    cl->barrier(readable, to_write);
    const r::TextureHandle reads[] = {farthest};
    cl->use_resources(reads, {});
    cl->begin_compute_pass(r::ComputePassDesc{});
    cl->set_pipeline(read);
    const std::uint32_t pc[4] = {kSize, kSize, dev->bindless_index(farthest), 0u};
    push(*cl, pc);
    cl->set_parameter_texture(r::BindingKind::Texture, cs.slot("gUint"), uints, r::TextureRange{});
    cl->set_parameter_buffer(r::BindingKind::StorageBuffer, cs.slot("gOut"), out, 0);
    cl->dispatch(1, 1, 1);
    cl->end_compute_pass();
    const r::BufferBarrier to_copy[] = {{out, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    cl->barrier({}, to_copy);
    cl->copy_buffer(out, 0, back, 0, ob.size);
    cl->end();
    submit_and_wait(*dev, cl);
    std::vector<float> got(kSize * kSize * 4);
    std::memcpy(got.data(), dev->map(back), ob.size);
    dev->unmap(back);
    std::printf("    a row of resolved depths: %.2f %.2f %.2f %.2f\n", static_cast<double>(got[0]), static_cast<double>(got[4]), static_cast<double>(got[8]), static_cast<double>(got[12]));
    for (std::uint32_t i = 0; i < kSize * kSize; ++i) JAGE_CHECK(got[i * 4] == (i % kSize < (minimum ? 3u : 2u) ? 0.25f : 0.75f));
    dev->destroy_command_list(cl);
    for (const r::TextureHandle t : {samples, farthest, uints}) dev->destroy(t);
    for (const r::BufferHandle b : {vb, out, back}) dev->destroy(b);
    dev->destroy(read);
    dev->destroy(draw);
    dev->wait_idle();
}

}  // namespace

JAGE_TEST(reference, a_multisampled_depth_resolves_to_the_farthest_sample) { check_depth_resolve(false); }
JAGE_TEST(reference, a_minimum_depth_resolve_keeps_the_nearest_sample_of_a_partial_pixel) { check_depth_resolve(true); }

// A bindless index read after its texture's deferred release names nothing: zeros, not the texels the freed texture held (manual 08, "Released indices").
// In rhi.lists, which runs without Metal's layers: its shader validation answers a read through a freed id with zeros by itself.
namespace {
void check_released_bindless_index(std::unique_ptr<r::Device> dev, [[maybe_unused]] std::uint64_t messages_before) {
    if (!dev) return;
    if (!dev->capabilities().compute) { std::printf("    the device class runs no compute: a released bindless index read by rhi/storage_read.slang is not checked, skipped\n"); return; }
    Stage cs;
    JAGE_CHECK(compile(*dev, "storage_read.slang", "csRead", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    const r::PipelineHandle pipe = compute_pipeline(*dev, cs, "released-read");
    constexpr std::uint32_t kSize = 4;
    r::TextureDesc td;
    td.format = r::Format::RGBA8Unorm;
    td.width = td.height = kSize;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    td.name = "released-texture";
    const r::TextureHandle texture = dev->create_texture(td);
    r::TextureDesc pd = td;
    pd.format = r::Format::RGBA8Uint;
    pd.usage = r::TextureUsage::Sampled;
    pd.name = "released-parameter";
    const r::TextureHandle parameter = dev->create_texture(pd);
    td.name = "released-other";
    const r::TextureHandle other = dev->create_texture(td);
    JAGE_CHECK(texture.valid() && parameter.valid() && other.valid());
    const std::uint32_t index = dev->bindless_index(texture), other_index = dev->bindless_index(other);
    JAGE_CHECK(index != r::kInvalidBindless && other_index != r::kInvalidBindless);
    r::BufferDesc ob;
    ob.size = kSize * kSize * 16;
    ob.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    ob.name = "released-read-out";
    const r::BufferHandle out = dev->create_buffer(ob);
    ob.usage = r::BufferUsage::CopyDest;
    ob.memory = r::MemoryKind::Readback;
    ob.name = "released-read-back";
    const r::BufferHandle back = dev->create_buffer(ob);
    std::vector<r::BufferHandle> keep;
    const std::vector<std::uint8_t> texels(kSize * kSize * 4, 200), other_texels(kSize * kSize * 4, 100);
    // the texels the shader loads through `from`; the first read uploads the textures
    bool first = true;
    const auto read = [&](std::uint32_t from) {
        r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "released-read");
        cl->begin();
        if (first) {
            const r::TextureBarrier to_copy[] = {{texture, r::ResourceState::Common, r::ResourceState::CopyDest}, {other, r::ResourceState::Common, r::ResourceState::CopyDest}};
            cl->barrier(to_copy, {});
            upload(*dev, cl, texture, 0, 0, texels, 1, keep);
            upload(*dev, cl, other, 0, 0, other_texels, 1, keep);
            const r::TextureBarrier to_read[] = {{texture, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}, {other, r::ResourceState::CopyDest, r::ResourceState::ShaderRead},
                                                 {parameter, r::ResourceState::Common, r::ResourceState::ShaderRead}};
            cl->barrier(to_read, {});
            const r::TextureHandle reads[] = {texture, other};
            cl->use_resources(reads, {});
        } else if (from == other_index) {
            cl->use_resources({&other, 1}, {});
        }
        const r::BufferBarrier to_write[] = {{out, first ? r::ResourceState::Common : r::ResourceState::CopySource, r::ResourceState::ShaderWrite}};
        cl->barrier({}, to_write);
        r::ComputePassDesc cp;
        cp.name = "released-read";
        cl->begin_compute_pass(cp);
        cl->set_pipeline(pipe);
        const std::uint32_t pc[4] = {kSize, kSize, from, 0u};
        push(*cl, pc);
        cl->set_parameter_texture(r::BindingKind::Texture, cs.slot("gUint"), parameter, r::TextureRange{});
        cl->set_parameter_buffer(r::BindingKind::StorageBuffer, cs.slot("gOut"), out, 0);
        cl->dispatch(1, 1, 1);
        cl->end_compute_pass();
        const r::BufferBarrier to_copy[] = {{out, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
        cl->barrier({}, to_copy);
        cl->copy_buffer(out, 0, back, 0, ob.size);
        cl->end();
        submit_and_wait(*dev, cl);
        std::vector<float> got(kSize * kSize * 4);
        std::memcpy(got.data(), dev->map(back), ob.size);
        dev->unmap(back);
        dev->destroy_command_list(cl);
        first = false;
        return got;
    };
    const auto off = [](const std::vector<float>& got, float want) {
        std::uint32_t n = 0;
        for (const float v : got) if (std::fabs(v - want) > 1.0f / 510.0f) ++n;
        return n;
    };
    const std::uint32_t wrong_alive = off(read(index), 200.0f / 255.0f);
    dev->destroy(texture);
    for (std::uint32_t i = 0; i < dev->frames_in_flight() + 2; ++i) { dev->begin_frame(); dev->end_frame(); }
    dev->wait_idle();
    // the read between them leaves other values in the output, so the read of the released index is seen to write
    const std::uint32_t wrong_other = off(read(other_index), 100.0f / 255.0f);
    const std::vector<float> released = read(index);
    std::uint32_t zeros = 0, ones = 0;
    for (const float v : released) { if (v == 0.0f) ++zeros; if (v == 1.0f) ++ones; }
    std::printf("    alive %u and other %u of %u values off; released: %u zeros, %u ones (first %.6f)\n", wrong_alive, wrong_other, kSize * kSize * 4, zeros, ones, static_cast<double>(released[0]));
    JAGE_CHECK(wrong_alive == 0 && wrong_other == 0);
    // a Vulkan device without null descriptors, as one with fixed tables, puts the white texture there
    bool white_stands_in = false;
#if defined(JAGE_RHI_VULKAN)
    r::VulkanDeviceReport report;
    white_stands_in = r::vulkan_device_report(*dev, report) && !report.null_descriptors && ones == released.size();
#endif
    // the GL device's slot map leaves a handle without a texture out, which the slots form reads as white (manual 08, "Released indices")
    if (dev->capabilities().backend == r::Backend::Gles) white_stands_in = ones == released.size();
    JAGE_CHECK(zeros == released.size() || white_stands_in);
    JAGE_CHECK(dev->gpu_errors() == 0);
    for (r::BufferHandle b : keep) dev->destroy(b);
    dev->destroy(parameter);
    dev->destroy(other);
    dev->destroy(out);
    dev->destroy(back);
    dev->destroy(pipe);
    dev->wait_idle();
#if defined(JAGE_RHI_VULKAN)
    dev.reset();
    JAGE_CHECK(r::vulkan_validation_messages_in_process() == messages_before);
#endif
}
}  // namespace

JAGE_TEST(lists, a_released_bindless_index_reads_zeros_and_not_the_texture_it_named) {
    r::DeviceDesc dd = storage_desc();
#if defined(JAGE_RHI_VULKAN)
    const std::uint64_t messages_before = r::vulkan_validation_messages_in_process();
#else
    dd.validation = false;
    const std::uint64_t messages_before = 0;
#endif
    check_released_bindless_index(jage::test::create_native_device(dd, "a released bindless index"), messages_before);
}

// The same for a bindless buffer: the first word read through its released index is zero, not the freed buffer's.
JAGE_TEST(lists, a_released_bindless_buffer_index_reads_zero_and_not_the_buffer_it_named) {
    r::DeviceDesc dd = storage_desc();
#if defined(JAGE_RHI_VULKAN)
    const std::uint64_t messages_before = r::vulkan_validation_messages_in_process();
#else
    dd.validation = false;
#endif
    if (jage::test::not_under_forced_gles("a released bindless buffer index", "texture slots have no buffer table: compute.slang's slots form reads the parameter buffer gSource")) return;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "a released bindless buffer index");
    if (!dev) return;
    Stage cs;
    JAGE_CHECK(compile(*dev, "compute.slang", "csMain", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    const r::PipelineHandle pipe = compute_pipeline(*dev, cs, "released-buffer-read");
    const auto source = [&](float word, const char* name) {
        r::BufferDesc sb;
        sb.size = 16;
        sb.usage = r::BufferUsage::Storage | r::BufferUsage::Bindless;
        sb.memory = r::MemoryKind::Upload;
        sb.name = name;
        return dev->create_buffer(sb, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&word), 4));
    };
    const r::BufferHandle buffer = source(3.0f, "released-buffer"), other = source(5.0f, "released-other-buffer");
    JAGE_CHECK(buffer.valid() && other.valid());
    const std::uint32_t index = dev->bindless_index(buffer), other_index = dev->bindless_index(other);
    JAGE_CHECK(index != r::kInvalidBindless && other_index != r::kInvalidBindless);
    r::BufferDesc bd;
    bd.size = 4;
    bd.usage = r::BufferUsage::CopyDest;
    bd.memory = r::MemoryKind::Readback;
    bd.name = "released-buffer-back";
    const r::BufferHandle back = dev->create_buffer(bd);
    // csMain doubles the output's word, zero here, and adds the first word of the bindless buffer `from`
    const auto read = [&](std::uint32_t from) {
        const float zero = 0.0f;
        r::BufferDesc ob;
        ob.size = 4;
        ob.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
        ob.memory = r::MemoryKind::Device;
        ob.name = "released-buffer-out";
        const r::BufferHandle out = dev->create_buffer(ob, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&zero), 4));
        r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "released-buffer-read");
        cl->begin();
        const r::BufferBarrier to_write[] = {{out, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
        cl->barrier({}, to_write);
        r::ComputePassDesc cp;
        cp.name = "released-buffer-read";
        cl->begin_compute_pass(cp);
        cl->set_pipeline(pipe);
        const std::uint32_t pc[4] = {1u, from, 0u, 0u};
        push(*cl, pc);
        cl->set_parameter_buffer(r::BindingKind::StorageBuffer, cs.slot("gData"), out, 0);
        cl->dispatch(1, 1, 1);
        cl->end_compute_pass();
        const r::BufferBarrier to_copy[] = {{out, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
        cl->barrier({}, to_copy);
        cl->copy_buffer(out, 0, back, 0, 4);
        cl->end();
        submit_and_wait(*dev, cl);
        float got = -1.0f;
        std::memcpy(&got, dev->map(back), 4);
        dev->unmap(back);
        dev->destroy_command_list(cl);
        dev->destroy(out);
        return got;
    };
    const float alive = read(index);
    dev->destroy(buffer);
    for (std::uint32_t i = 0; i < dev->frames_in_flight() + 2; ++i) { dev->begin_frame(); dev->end_frame(); }
    dev->wait_idle();
    const float live = read(other_index), released = read(index);
    std::printf("    alive %g, other %g, released %g\n", static_cast<double>(alive), static_cast<double>(live), static_cast<double>(released));
    JAGE_CHECK(alive == 3.0f && live == 5.0f);
    JAGE_CHECK(released == 0.0f);
    JAGE_CHECK(dev->gpu_errors() == 0);
    dev->destroy(other);
    dev->destroy(back);
    dev->destroy(pipe);
    dev->wait_idle();
#if defined(JAGE_RHI_VULKAN)
    dev.reset();
    JAGE_CHECK(r::vulkan_validation_messages_in_process() == messages_before);
#endif
}

// An RGBA8Uint target cleared to integers reads back those integers: integer clear values, not float bits (every backend).
JAGE_TEST(reference, storage_an_integer_target_clears_to_its_integer_values) {
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(storage_desc(), "integer clear");
    if (!dev) return;
    JAGE_CHECK(dev->supports_format(r::Format::RGBA8Uint, r::TextureUsage::RenderTarget | r::TextureUsage::CopySource));
    r::TextureDesc td;
    td.format = r::Format::RGBA8Uint;
    td.width = td.height = 4;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "integer-clear";
    const r::TextureHandle tex = dev->create_texture(td);
    JAGE_CHECK(tex.valid());
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "integer-clear");
    cl->begin();
    const r::TextureBarrier to_target[] = {{tex, r::ResourceState::Undefined, r::ResourceState::RenderTarget}};
    cl->barrier(to_target, {});
    r::RenderPassDesc rp;
    rp.name = "integer-clear";
    rp.color_count = 1;
    rp.colors[0].texture = tex;
    rp.colors[0].load = r::LoadOp::Clear;
    rp.colors[0].clear[0] = 1.0f;
    rp.colors[0].clear[1] = 2.0f;
    rp.colors[0].clear[2] = 3.0f;
    rp.colors[0].clear[3] = 200.0f;
    cl->begin_render_pass(rp);
    cl->end_render_pass();
    const r::TextureBarrier to_copy[] = {{tex, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
    cl->barrier(to_copy, {});
    cl->end();
    submit_and_wait(*dev, cl);
    const std::vector<std::uint8_t> got = read_back(*dev, tex, 0, 0);
    std::uint32_t wrong = 0;
    for (std::uint32_t i = 0; i < 16; ++i) {
        const std::uint8_t want[4] = {1, 2, 3, 200};
        if (got.size() < (i + 1) * 4 || std::memcmp(got.data() + i * 4, want, 4) != 0) ++wrong;
    }
    std::printf("    rgba8-uint clear: %u texels off (first %u %u %u %u)\n", wrong, got.size() >= 4 ? got[0] : 0u, got.size() >= 4 ? got[1] : 0u, got.size() >= 4 ? got[2] : 0u, got.size() >= 4 ? got[3] : 0u);
    JAGE_CHECK(wrong == 0);
    dev->destroy(tex);
    dev->destroy_command_list(cl);
    dev->wait_idle();
}

// A fragment stage writes every pixel's coordinates into a storage texture beside its colour target.
JAGE_TEST(reference, storage_a_fragment_stage_writes_a_storage_texture) {
    std::unique_ptr<r::Device> dev = storage_suite_device();
    if (!dev) return;
    if (!dev->capabilities().fragment_storage_textures) { std::printf("    the device writes no textures from fragment stages: skipped\n"); return; }
    Stage vs, fs;
    JAGE_CHECK(compile(*dev, "storage_fragment.slang", "vsFull", r::ShaderStage::Vertex, vs) && compile(*dev, "storage_fragment.slang", "fsWrite", r::ShaderStage::Fragment, fs));
    if (vs.object == nullptr || fs.object == nullptr) return;
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.fragment = fs.object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = 1;
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.name = "storage-fragment";
    const r::PipelineHandle pipe = dev->create_graphics_pipeline(pd);
    constexpr std::uint32_t kSize = 8;
    r::TextureDesc cd;
    cd.width = cd.height = kSize;
    cd.usage = r::TextureUsage::RenderTarget;
    cd.name = "storage-fragment-target";
    const r::TextureHandle target = dev->create_texture(cd);
    r::TextureDesc wd;
    wd.format = r::Format::RGBA32Float;
    wd.width = wd.height = kSize;
    wd.usage = r::TextureUsage::Storage | r::TextureUsage::CopySource;
    wd.name = "storage-fragment-written";
    const r::TextureHandle written = dev->create_texture(wd);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "storage-fragment");
    cl->begin();
    const r::TextureBarrier before[] = {{target, r::ResourceState::Undefined, r::ResourceState::RenderTarget}, {written, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
    cl->barrier(before, {});
    r::RenderPassDesc rp;
    rp.name = "storage-fragment";
    rp.color_count = 1;
    rp.colors[0].texture = target;
    cl->begin_render_pass(rp);
    cl->set_pipeline(pipe);
    cl->set_viewport(r::Viewport{0, 0, static_cast<float>(kSize), static_cast<float>(kSize), 0, 1});
    cl->set_scissor(r::Rect{0, 0, kSize, kSize});
    cl->set_parameter_texture(r::BindingKind::StorageTexture, fs.slot("gWritten"), written, r::TextureRange{});
    cl->draw(3, 1, 0, 0);
    cl->end_render_pass();
    const r::TextureBarrier after[] = {{written, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    cl->barrier(after, {});
    cl->end();
    submit_and_wait(*dev, cl);
    const std::vector<std::uint8_t> got = read_back(*dev, written, 0, 0);
    std::uint32_t wrong = 0;
    for (std::uint32_t y = 0; y < kSize; ++y)
        for (std::uint32_t x = 0; x < kSize; ++x) {
            float v[4];
            std::memcpy(v, got.data() + (y * kSize + x) * 16, 16);
            if (v[0] != static_cast<float>(x) || v[1] != static_cast<float>(y) || v[2] != 1.0f) ++wrong;
        }
    JAGE_CHECK(wrong == 0);
    dev->destroy(target);
    dev->destroy(written);
    dev->destroy(pipe);
    dev->destroy_command_list(cl);
    dev->wait_idle();
}

// Two stages of separate modules declare different textures at one register: one bind at that slot reaches both (D3D12 splits it per stage).
JAGE_TEST(reference, storage_a_slot_both_stages_declare_binds_the_texture_in_both) {
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(storage_desc(), "stage split");
    if (!dev) return;
    Stage vs, fs;
    JAGE_CHECK(compile(*dev, "stage_split_vs.slang", "vsSplit", r::ShaderStage::Vertex, vs) && compile(*dev, "stage_split_fs.slang", "fsSplit", r::ShaderStage::Fragment, fs));
    if (vs.object == nullptr || fs.object == nullptr) return;
    JAGE_CHECK(vs.slot("gVertexInput") == fs.slot("gFragmentInput"));
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.object.get();
    pd.fragment = fs.object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = 1;
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.name = "stage-split";
    const r::PipelineHandle pipe = dev->create_graphics_pipeline(pd);
    JAGE_CHECK(pipe.valid());
    r::TextureDesc sd;
    sd.width = 2;
    sd.height = 1;
    sd.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest;
    sd.name = "stage-split-source";
    const r::TextureHandle source = dev->create_texture(sd);
    r::TextureDesc cd;
    cd.width = cd.height = 4;
    cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    cd.name = "stage-split-target";
    const r::TextureHandle target = dev->create_texture(cd);
    const std::vector<std::uint8_t> texels = {255, 0, 0, 255, 0, 255, 0, 255};
    std::vector<r::BufferHandle> keep;
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "stage-split");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{source, r::ResourceState::Common, r::ResourceState::CopyDest}};
    cl->barrier(to_copy, {});
    upload(*dev, cl, source, 0, 0, texels, 1, keep);
    const r::TextureBarrier before[] = {{source, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}, {target, r::ResourceState::Undefined, r::ResourceState::RenderTarget}};
    cl->barrier(before, {});
    r::RenderPassDesc rp;
    rp.name = "stage-split";
    rp.color_count = 1;
    rp.colors[0].texture = target;
    cl->begin_render_pass(rp);
    cl->set_pipeline(pipe);
    cl->set_viewport(r::Viewport{0, 0, 4.0f, 4.0f, 0, 1});
    cl->set_scissor(r::Rect{0, 0, 4, 4});
    cl->set_parameter_texture(r::BindingKind::Texture, fs.slot("gFragmentInput"), source, r::TextureRange{});
    cl->draw(3, 1, 0, 0);
    cl->end_render_pass();
    const r::TextureBarrier after[] = {{target, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
    cl->barrier(after, {});
    cl->end();
    submit_and_wait(*dev, cl);
    const std::vector<std::uint8_t> got = read_back(*dev, target, 0, 0);
    std::uint32_t wrong = 0;
    for (std::uint32_t i = 0; i < 16 && got.size() >= 64; ++i) {
        const int want[4] = {128, 128, 0, 255};
        for (std::uint32_t c = 0; c < 4; ++c) if (std::abs(static_cast<int>(got[i * 4 + c]) - want[c]) > 1) ++wrong;
    }
    std::printf("    both stages' texels: %u channels off (first %u %u %u %u)\n", wrong, got.size() >= 4 ? got[0] : 0u, got.size() >= 4 ? got[1] : 0u, got.size() >= 4 ? got[2] : 0u, got.size() >= 4 ? got[3] : 0u);
    JAGE_CHECK(got.size() >= 64 && wrong == 0);
    for (r::BufferHandle b : keep) dev->destroy(b);
    dev->destroy(source);
    dev->destroy(target);
    dev->destroy(pipe);
    dev->destroy_command_list(cl);
    dev->wait_idle();
}

// What the device answers for storage per format (manual 08, "Storage textures"): the guaranteed set holds everywhere, never sRGB, depth or BC.
JAGE_TEST(reference, storage_the_format_query_holds_the_guaranteed_set_and_refuses_the_rest) {
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(storage_desc(), "format query");
    if (!dev) return;
    std::string line;
    for (std::uint32_t f = 1; f < static_cast<std::uint32_t>(r::Format::Count); ++f) {
        const auto format = static_cast<r::Format>(f);
        const bool write = dev->supports_format(format, r::TextureUsage::Storage), rw = dev->supports_format(format, r::TextureUsage::Storage | r::TextureUsage::StorageRead);
        line += std::string(r::format_name(format)) + (rw ? " rw" : write ? " w" : " -") + (f % 8 == 0 ? "\n     " : ", ");
        if (r::format_is_depth(format) || r::format_is_compressed(format) || format == r::Format::RGBA8Srgb || format == r::Format::BGRA8Srgb) JAGE_CHECK(!write && !rw);
        JAGE_CHECK(!rw || write);
    }
    std::printf("    %s: %s\n", std::string(r::backend_name(dev->capabilities().backend)).c_str(), line.c_str());
    const bool gles = dev->capabilities().backend == r::Backend::Gles;
    if (gles && !dev->capabilities().storage_textures) {
        std::printf("    gles: the class has no storage textures, so no format answers storage\n");
        for (std::uint32_t f = 1; f < static_cast<std::uint32_t>(r::Format::Count); ++f) JAGE_CHECK(!dev->supports_format(static_cast<r::Format>(f), r::TextureUsage::Storage));
        return;
    }
    // OpenGL ES 3.1's image formats have no two-channel 32-bit format
    for (const r::Format f : {r::Format::RGBA8Unorm, r::Format::RGBA8Uint, r::Format::RGBA16Float, r::Format::R32Float, r::Format::RG32Float, r::Format::RGBA32Float, r::Format::R32Uint, r::Format::RG32Uint, r::Format::RGBA32Uint})
        JAGE_CHECK(dev->supports_format(f, r::TextureUsage::Storage) == !(gles && (f == r::Format::RG32Float || f == r::Format::RG32Uint)));
    JAGE_CHECK(dev->supports_format(r::Format::R32Float, r::TextureUsage::Storage | r::TextureUsage::StorageRead));
    JAGE_CHECK(dev->supports_format(r::Format::R32Uint, r::TextureUsage::Storage | r::TextureUsage::StorageRead));
    JAGE_CHECK(!dev->supports_format(r::Format::R32Float, r::TextureUsage::StorageRead));
}

// 16-bit UNORM formats (R16Unorm, RG16Unorm, RGBA16Unorm): linear filter capability query, 65536-level ramps sampled at texel centres bit-exactly and read back byte for byte.
namespace {
void check_unorm16_sampling(std::unique_ptr<r::Device> dev) {
    if (!dev) return;
    if (!dev->capabilities().compute) { std::printf("    the device class runs no compute: rhi.gles norm16_texels_reach_a_fragment_stage_bit_exact reads the formats there, skipped\n"); return; }
    if (dev->capabilities().backend == r::Backend::Gles && !dev->supports_format(r::Format::RGBA16Unorm, r::TextureUsage::Sampled)) { std::printf("    the OpenGL ES driver has no EXT_texture_norm16: the 16-bit unorm formats are not sampled, skipped\n"); return; }
    JAGE_CHECK(!dev->supports_format(r::Format::R16Unorm, r::TextureUsage::SampledLinear));
    JAGE_CHECK(!dev->supports_format(r::Format::RGBA8Uint, r::TextureUsage::Sampled | r::TextureUsage::SampledLinear));
    JAGE_CHECK(!dev->supports_format(r::Format::R32Uint, r::TextureUsage::Sampled | r::TextureUsage::SampledLinear));
    Stage cs;
    JAGE_CHECK(compile(*dev, "storage_read.slang", "csRead", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    const r::PipelineHandle pipe = compute_pipeline(*dev, cs, "unorm16-read");
    constexpr std::uint32_t kSide = 256, kTexels = kSide * kSide;
    // dummy uint texture for gUint slot
    r::TextureDesc ud;
    ud.format = r::Format::RGBA8Uint;
    ud.width = ud.height = 1;
    ud.usage = r::TextureUsage::Sampled;
    ud.name = "unorm16-dummy-uint";
    const r::TextureHandle dummy_uint = dev->create_texture(ud);
    r::SamplerDesc lin_desc;
    lin_desc.min = lin_desc.mag = lin_desc.mip = r::Filter::Linear;
    lin_desc.u = lin_desc.v = lin_desc.w = r::AddressMode::ClampToEdge;
    lin_desc.name = "unorm16-linear";
    const r::SamplerHandle linear_sampler = dev->create_sampler(lin_desc);
    r::SamplerDesc pt_desc = lin_desc;
    pt_desc.min = pt_desc.mag = pt_desc.mip = r::Filter::Nearest;
    pt_desc.name = "unorm16-nearest";
    const r::SamplerHandle nearest_sampler = dev->create_sampler(pt_desc);
    r::BufferDesc ob;
    ob.size = static_cast<std::uint64_t>(kTexels) * 16;
    ob.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    ob.name = "unorm16-out";
    const r::BufferHandle out = dev->create_buffer(ob);
    ob.usage = r::BufferUsage::CopyDest;
    ob.memory = r::MemoryKind::Readback;
    ob.name = "unorm16-back";
    const r::BufferHandle back = dev->create_buffer(ob);
    JAGE_CHECK(dummy_uint.valid() && linear_sampler.valid() && nearest_sampler.valid() && out.valid() && back.valid());
    struct Case { r::Format fmt; std::uint32_t channels; };
    const Case cases[] = {{r::Format::R16Unorm, 1}, {r::Format::RG16Unorm, 2}, {r::Format::RGBA16Unorm, 4}};
    std::vector<r::BufferHandle> keep;
    for (std::size_t ci = 0; ci < 3; ++ci) {
        const Case& c = cases[ci];
        const bool sampled = dev->supports_format(c.fmt, r::TextureUsage::Sampled | r::TextureUsage::CopyDest | r::TextureUsage::CopySource);
        const bool linear = dev->supports_format(c.fmt, r::TextureUsage::Sampled | r::TextureUsage::SampledLinear);
        JAGE_CHECK(sampled);
        if (dev->capabilities().backend == r::Backend::Metal || dev->capabilities().backend == r::Backend::D3D12) JAGE_CHECK(linear);
        r::TextureDesc td;
        td.format = c.fmt;
        td.width = td.height = kSide;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = r::format_name(c.fmt);
        const r::TextureHandle tex = dev->create_texture(td);
        JAGE_CHECK(tex.valid());
        std::vector<std::uint8_t> src(static_cast<std::size_t>(kTexels) * c.channels * 2);
        for (std::uint32_t i = 0; i < kTexels; ++i) {
            const std::uint16_t vals[4] = {
                static_cast<std::uint16_t>(i),
                static_cast<std::uint16_t>(65535u - i),
                static_cast<std::uint16_t>((i * 257u) & 65535u),
                static_cast<std::uint16_t>((i ^ 0xA55Au) & 65535u),
            };
            std::memcpy(src.data() + static_cast<std::size_t>(i) * c.channels * 2, vals, c.channels * 2);
        }
        r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "unorm16-test");
        cl->begin();
        if (ci == 0) {
            const r::TextureBarrier du[] = {{dummy_uint, r::ResourceState::Common, r::ResourceState::ShaderRead}};
            cl->barrier(du, {});
        }
        const r::TextureBarrier to_dst[] = {{tex, r::ResourceState::Common, r::ResourceState::CopyDest}};
        cl->barrier(to_dst, {});
        upload(*dev, cl, tex, 0, 0, src, 1, keep);
        const r::TextureBarrier to_read[] = {{tex, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}};
        cl->barrier(to_read, {});
        const r::BufferBarrier to_write[] = {{out, ci == 0 ? r::ResourceState::Common : r::ResourceState::CopySource, r::ResourceState::ShaderWrite}};
        cl->barrier({}, to_write);
        r::ComputePassDesc cp;
        cp.name = "unorm16-sample";
        const r::TextureHandle reads[] = {tex};
        cl->use_resources(reads, {});
        cl->begin_compute_pass(cp);
        cl->set_pipeline(pipe);
        const std::uint32_t samp_idx = dev->bindless_index(linear ? linear_sampler : nearest_sampler);
        const std::uint32_t pc[4] = {kSide, kSide, dev->bindless_index(tex), 2u + samp_idx};
        push(*cl, pc);
        cl->set_parameter_texture(r::BindingKind::Texture, cs.slot("gUint"), dummy_uint, r::TextureRange{});
        cl->set_parameter_buffer(r::BindingKind::StorageBuffer, cs.slot("gOut"), out, 0);
        cl->dispatch(kSide / 8, kSide / 8, 1);
        cl->end_compute_pass();
        const r::BufferBarrier to_copy[] = {{out, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
        cl->barrier({}, to_copy);
        cl->copy_buffer(out, 0, back, 0, ob.size);
        const r::TextureBarrier to_src[] = {{tex, r::ResourceState::ShaderRead, r::ResourceState::CopySource}};
        cl->barrier(to_src, {});
        cl->end();
        submit_and_wait(*dev, cl);
        std::vector<float> got(static_cast<std::size_t>(kTexels) * 4);
        std::memcpy(got.data(), dev->map(back), ob.size);
        dev->unmap(back);
        std::uint32_t wrong = 0;
        for (std::uint32_t i = 0; i < kTexels; ++i) {
            const std::uint16_t want[4] = {
                static_cast<std::uint16_t>(i),
                c.channels >= 2 ? static_cast<std::uint16_t>(65535u - i) : static_cast<std::uint16_t>(0u),
                c.channels >= 4 ? static_cast<std::uint16_t>((i * 257u) & 65535u) : static_cast<std::uint16_t>(0u),
                c.channels >= 4 ? static_cast<std::uint16_t>((i ^ 0xA55Au) & 65535u) : static_cast<std::uint16_t>(65535u),
            };
            for (std::uint32_t ch = 0; ch < 4; ++ch) {
                const long q = std::lround(static_cast<double>(got[static_cast<std::size_t>(i) * 4 + ch]) * 65535.0);
                if (q != static_cast<long>(want[ch])) ++wrong;
            }
        }
        const bool rb_exact = read_back(*dev, tex, 0, 0) == src;
        std::printf("    %s: linear=%d, sampled_wrong=%u/262144, readback_exact=%d\n", std::string(r::format_name(c.fmt)).c_str(), linear ? 1 : 0, wrong, rb_exact ? 1 : 0);
        JAGE_CHECK(wrong == 0 && rb_exact);
        dev->destroy_command_list(cl);
        dev->destroy(tex);
    }
    for (r::BufferHandle b : keep) dev->destroy(b);
    dev->destroy(dummy_uint);
    dev->destroy(linear_sampler);
    dev->destroy(nearest_sampler);
    dev->destroy(out);
    dev->destroy(back);
    dev->destroy(pipe);
    dev->wait_idle();
}
}  // namespace

JAGE_TEST(reference, unorm16_formats_sample_at_texel_centres_and_read_back_bit_exact) {
    check_unorm16_sampling(jage::test::create_native_device(storage_desc(), "16-bit unorm formats"));
}

// Initial-data uploads of R16Unorm, RG16Unorm and RGBA16Unorm leave each image in its requested layout (ShaderRead or CopyDest) for sampling and copy readback.
namespace {
void check_unorm16_upload_layouts(std::unique_ptr<r::Device> dev) {
    if (!dev) return;
    if (!dev->capabilities().compute) { std::printf("    the device class runs no compute: rhi.gles norm16_texels_reach_a_fragment_stage_bit_exact reads the formats there, skipped\n"); return; }
    if (dev->capabilities().backend == r::Backend::Gles && !dev->supports_format(r::Format::RGBA16Unorm, r::TextureUsage::Sampled)) { std::printf("    the OpenGL ES driver has no EXT_texture_norm16: the 16-bit unorm formats are not sampled, skipped\n"); return; }
    Stage cs;
    JAGE_CHECK(compile(*dev, "storage_read.slang", "csRead", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    const r::PipelineHandle pipe = compute_pipeline(*dev, cs, "unorm16-layout-read");
    constexpr std::uint32_t kSide = 8, kTexels = kSide * kSide;
    const std::uint8_t zero4[4] = {};
    r::TextureDesc ud;
    ud.format = r::Format::RGBA8Uint;
    ud.width = ud.height = 1;
    ud.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest;
    ud.upload_state = r::ResourceState::ShaderRead;
    ud.name = "unorm16-layout-dummy-uint";
    const r::TextureHandle dummy_uint = dev->create_texture(ud, zero4);
    r::BufferDesc ob;
    ob.size = static_cast<std::uint64_t>(kTexels) * 16;
    ob.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    ob.name = "unorm16-layout-out";
    const r::BufferHandle out = dev->create_buffer(ob);
    ob.usage = r::BufferUsage::CopyDest;
    ob.memory = r::MemoryKind::Readback;
    ob.name = "unorm16-layout-back";
    const r::BufferHandle back = dev->create_buffer(ob);
    JAGE_CHECK(dummy_uint.valid() && out.valid() && back.valid());
    struct Case { r::Format fmt; std::uint32_t channels; };
    const Case cases[] = {{r::Format::R16Unorm, 1}, {r::Format::RG16Unorm, 2}, {r::Format::RGBA16Unorm, 4}};
    bool first_out = true;
    for (const Case& c : cases) {
        std::vector<std::uint8_t> src(static_cast<std::size_t>(kTexels) * c.channels * 2);
        for (std::uint32_t i = 0; i < kTexels; ++i) {
            const std::uint16_t vals[4] = {
                static_cast<std::uint16_t>(i * 1023u),
                static_cast<std::uint16_t>(65535u - i * 1023u),
                static_cast<std::uint16_t>((i * 773u + 19u) & 65535u),
                static_cast<std::uint16_t>((i * 521u ^ 0x5A5Au) & 65535u),
            };
            std::memcpy(src.data() + static_cast<std::size_t>(i) * c.channels * 2, vals, c.channels * 2);
        }
        for (const r::ResourceState upload_state : {r::ResourceState::ShaderRead, r::ResourceState::CopyDest}) {
            r::TextureDesc td;
            td.format = c.fmt;
            td.width = td.height = kSide;
            td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
            td.upload_state = upload_state;
            const std::string tname = std::string(r::format_name(c.fmt)) + (upload_state == r::ResourceState::ShaderRead ? "-sr" : "-cd");
            td.name = tname;
            const r::TextureHandle tex = dev->create_texture(td, src);
            JAGE_CHECK(tex.valid());
            r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "unorm16-layout-test");
            cl->begin();
            if (upload_state == r::ResourceState::CopyDest) {
                const r::TextureBarrier to_read[] = {{tex, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}};
                cl->barrier(to_read, {});
            }
            const r::BufferBarrier to_write[] = {{out, first_out ? r::ResourceState::Common : r::ResourceState::CopySource, r::ResourceState::ShaderWrite}};
            first_out = false;
            cl->barrier({}, to_write);
            r::ComputePassDesc cp;
            cp.name = "unorm16-layout-load";
            const r::TextureHandle reads[] = {tex};
            cl->use_resources(reads, {});
            cl->begin_compute_pass(cp);
            cl->set_pipeline(pipe);
            const std::uint32_t pc[4] = {kSide, kSide, dev->bindless_index(tex), 0u};
            push(*cl, pc);
            cl->set_parameter_texture(r::BindingKind::Texture, cs.slot("gUint"), dummy_uint, r::TextureRange{});
            cl->set_parameter_buffer(r::BindingKind::StorageBuffer, cs.slot("gOut"), out, 0);
            cl->dispatch(kSide / 8, kSide / 8, 1);
            cl->end_compute_pass();
            const r::BufferBarrier to_copy[] = {{out, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
            cl->barrier({}, to_copy);
            cl->copy_buffer(out, 0, back, 0, ob.size);
            const r::TextureBarrier to_src[] = {{tex, r::ResourceState::ShaderRead, r::ResourceState::CopySource}};
            cl->barrier(to_src, {});
            cl->end();
            submit_and_wait(*dev, cl);
            std::vector<float> got(static_cast<std::size_t>(kTexels) * 4);
            std::memcpy(got.data(), dev->map(back), ob.size);
            dev->unmap(back);
            std::uint32_t wrong = 0;
            for (std::uint32_t i = 0; i < kTexels; ++i) {
                const std::uint16_t want[4] = {
                    static_cast<std::uint16_t>(i * 1023u),
                    c.channels >= 2 ? static_cast<std::uint16_t>(65535u - i * 1023u) : static_cast<std::uint16_t>(0u),
                    c.channels >= 4 ? static_cast<std::uint16_t>((i * 773u + 19u) & 65535u) : static_cast<std::uint16_t>(0u),
                    c.channels >= 4 ? static_cast<std::uint16_t>((i * 521u ^ 0x5A5Au) & 65535u) : static_cast<std::uint16_t>(65535u),
                };
                for (std::uint32_t ch = 0; ch < 4; ++ch) {
                    const long q = std::lround(static_cast<double>(got[static_cast<std::size_t>(i) * 4 + ch]) * 65535.0);
                    if (q != static_cast<long>(want[ch])) ++wrong;
                }
            }
            JAGE_CHECK(wrong == 0 && read_back(*dev, tex, 0, 0) == src);
            dev->destroy_command_list(cl);
            dev->destroy(tex);
        }
    }
    dev->destroy(dummy_uint);
    dev->destroy(out);
    dev->destroy(back);
    dev->destroy(pipe);
    dev->wait_idle();
}
}  // namespace

JAGE_TEST(reference, unorm16_initial_upload_transitions_all_three_formats_to_their_requested_layouts) {
    check_unorm16_upload_layouts(jage::test::create_native_device(storage_desc(), "16-bit unorm upload layouts"));
}

// The three bindless compute reads above on a GL device of each class, so the GL job proves them without a forced class.
JAGE_TEST(gles, the_bindless_compute_reads_of_rhi_reference_and_rhi_lists_hold_on_each_class) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : {r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        const std::string_view name = r::device_class_name(cls);
        std::printf("    %.*s:\n", static_cast<int>(name.size()), name.data());
        check_unorm16_sampling(jage::test::create_gles_device(cls, "16-bit unorm formats"));
        check_unorm16_upload_layouts(jage::test::create_gles_device(cls, "16-bit unorm upload layouts"));
#if defined(JAGE_RHI_VULKAN)
        const std::uint64_t messages_before = r::vulkan_validation_messages_in_process();
#else
        const std::uint64_t messages_before = 0;
#endif
        check_released_bindless_index(jage::test::create_gles_device(cls, "a released bindless index"), messages_before);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

namespace {
// Minimal DeviceBase whose backend format query always says yes, modelling a driver that reports storage bits on depth or compressed formats.
class PermissiveFormatDevice final : public r::DeviceBase {
public:
    explicit PermissiveFormatDevice(const r::DeviceDesc& desc = {}) : DeviceBase(desc) {}
    mutable std::uint32_t backend_queries = 0;
    const r::Capabilities& capabilities() const noexcept override { return caps_; }
    bool supports_format_backend(r::Format, std::uint32_t) const noexcept override { ++backend_queries; return true; }
    r::BufferHandle create_buffer(const r::BufferDesc&, std::span<const std::uint8_t>) override { return {}; }
    r::TextureHandle create_texture(const r::TextureDesc&, std::span<const std::uint8_t>) override { return {}; }
    r::SamplerHandle create_sampler(const r::SamplerDesc&) override { return {}; }
    std::unique_ptr<r::ShaderObject> create_shader(const r::ShaderDesc&) override { return nullptr; }
    r::PipelineHandle create_graphics_pipeline(const r::GraphicsPipelineDesc&) override { return {}; }
    r::PipelineHandle create_compute_pipeline(const r::ComputePipelineDesc&) override { return {}; }
    r::QueryPoolHandle create_query_pool(std::uint32_t) override { return {}; }
    void destroy(r::BufferHandle) override {}
    void destroy(r::TextureHandle) override {}
    void destroy(r::SamplerHandle) override {}
    void destroy(r::PipelineHandle) override {}
    void destroy(r::QueryPoolHandle) override {}
    bool alive(r::BufferHandle) const noexcept override { return false; }
    bool alive(r::TextureHandle) const noexcept override { return false; }
    bool alive(r::SamplerHandle) const noexcept override { return false; }
    bool alive(r::PipelineHandle) const noexcept override { return false; }
    std::uint32_t bindless_index(r::BufferHandle) const noexcept override { return 0; }
    std::uint32_t bindless_index(r::TextureHandle) const noexcept override { return 0; }
    std::uint32_t bindless_index(r::SamplerHandle) const noexcept override { return 0; }
    std::uint32_t bindless_alias(std::uint32_t, std::uint32_t) override { return 0; }
    std::uint32_t bindless_free(std::uint32_t) const noexcept override { return 0; }
    bool rebind_bindless(std::uint32_t, r::TextureHandle) override { return false; }
    r::TextureDesc texture_desc(r::TextureHandle) const noexcept override { return {}; }
    std::uint64_t buffer_size(r::BufferHandle) const noexcept override { return 0; }
    void* map(r::BufferHandle) override { return nullptr; }
    void unmap(r::BufferHandle) override {}
    r::CommandList* create_command_list(r::QueueType, std::string_view) override { return nullptr; }
    void destroy_command_list(r::CommandList*) override {}
    std::uint64_t submit(r::QueueType, std::span<r::CommandList* const>) override { return 0; }
    std::uint64_t completed_value(r::QueueType) const noexcept override { return 0; }
    std::uint64_t submitted_value(r::QueueType) const noexcept override { return 0; }
    void wait(r::QueueType, std::uint64_t) override {}
    void queue_wait(r::QueueType, r::QueueType, std::uint64_t) override {}
    void wait_idle() override {}
    bool resolve_timestamps(r::QueryPoolHandle, std::span<std::uint64_t>) override { return false; }
    r::SwapchainHandle create_swapchain(const r::SwapchainDesc&) override { return {}; }
    void resize_swapchain(r::SwapchainHandle, std::uint32_t, std::uint32_t) override {}
    void destroy_swapchain(r::SwapchainHandle) override {}
    r::TextureHandle acquire_image(r::SwapchainHandle) override { return {}; }
    void present(r::SwapchainHandle) override {}
    void pipeline_cache_flush() override {}
protected:
    void release_deferred(const r::Deferred&) override {}
private:
    r::Capabilities caps_{};
};
}  // namespace

// A driver reporting storage image support on depth, compressed or sRGB formats is refused by DeviceBase before the backend is asked.
JAGE_TEST(null, storage_refuses_depth_compressed_and_srgb_before_asking_the_backend) {
    PermissiveFormatDevice dev;
    const std::uint32_t w = r::TextureUsage::Storage, rw = r::TextureUsage::Storage | r::TextureUsage::StorageRead;
    for (std::uint32_t f = 1; f < static_cast<std::uint32_t>(r::Format::Count); ++f) {
        const auto fmt = static_cast<r::Format>(f);
        if (r::format_is_depth(fmt) || r::format_is_compressed(fmt) || r::format_is_srgb(fmt)) {
            dev.backend_queries = 0;
            JAGE_CHECK(!dev.supports_format(fmt, w) && !dev.supports_format(fmt, rw) && dev.backend_queries == 0);
        }
    }
    dev.backend_queries = 0;
    JAGE_CHECK(!dev.supports_format(r::Format::D32Float, w) && !dev.supports_format(r::Format::D32Float, rw));
    JAGE_CHECK(!dev.supports_format(r::Format::D32FloatS8, w) && !dev.supports_format(r::Format::D32FloatS8, rw));
    JAGE_CHECK(!dev.supports_format(r::Format::D16Unorm, w) && !dev.supports_format(r::Format::D16Unorm, rw));
    JAGE_CHECK(!dev.supports_format(r::Format::R32Float, r::TextureUsage::StorageRead));
    JAGE_CHECK(!dev.supports_format(r::Format::RGBA8Unorm, r::TextureUsage::SampledLinear));
    JAGE_CHECK(!dev.supports_format(r::Format::RGBA8Unorm, r::TextureUsage::DepthStencil));
    JAGE_CHECK(!dev.supports_format(r::Format::D32Float, r::TextureUsage::RenderTarget));
    JAGE_CHECK(!dev.supports_format(r::Format::BC7Unorm, r::TextureUsage::RenderTarget));
    JAGE_CHECK(!dev.supports_format(r::Format::Unknown, r::TextureUsage::Sampled));
    JAGE_CHECK(!dev.supports_format(r::Format::Count, r::TextureUsage::Sampled));
    JAGE_CHECK(dev.backend_queries == 0);
    // Permitted combinations still reach the backend query.
    JAGE_CHECK(dev.supports_format(r::Format::RGBA8Unorm, w) && dev.supports_format(r::Format::R32Float, rw));
    JAGE_CHECK(dev.supports_format(r::Format::D32Float, r::TextureUsage::DepthStencil | r::TextureUsage::Sampled));
    JAGE_CHECK(dev.supports_format(r::Format::D16Unorm, r::TextureUsage::DepthStencil | r::TextureUsage::Sampled));
    JAGE_CHECK(dev.backend_queries == 4);
}

namespace {
// What a native function saw, and on D3D12 the foreign heap it bound, which must outlive the list's submit.
struct NativeSeen {
    int calls = 0;
    r::NativeCommandContext context;
#if defined(_WIN32)
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> foreign;
#endif
};
bool record_native(const r::NativeCommandContext& context, void* user) {
    NativeSeen& seen = *static_cast<NativeSeen*>(user);
    ++seen.calls;
    seen.context = context;
#if defined(_WIN32)
    if (context.backend != r::Backend::D3D12 || context.device == nullptr || context.command_list == nullptr) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 4;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(static_cast<ID3D12Device*>(context.device)->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&seen.foreign)))) return false;
    ID3D12DescriptorHeap* heaps[] = {seen.foreign.Get()};
    static_cast<ID3D12GraphicsCommandList*>(context.command_list)->SetDescriptorHeaps(1, heaps);
#endif
    return true;
}
}  // namespace

// D3D12 must restore bindings after native commands change descriptor heaps.
JAGE_TEST(reference, storage_a_dispatch_after_native_commands_binds_again) {
    std::unique_ptr<r::Device> dev = storage_suite_device();
    if (!dev) return;
    Stage cs;
    JAGE_CHECK(compile(*dev, "storage_mip.slang", "csDown", r::ShaderStage::Compute, cs));
    if (cs.object == nullptr) return;
    const r::PipelineHandle pipe = compute_pipeline(*dev, cs, "storage-native");
    constexpr std::uint32_t kSize = 16;
    r::TextureDesc td;
    td.format = r::Format::RGBA16Float;
    td.width = td.height = kSize;
    td.mips = 2;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Storage | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "storage-native";
    const r::TextureHandle tex = dev->create_texture(td);
    JAGE_CHECK(tex.valid());
    std::vector<float> level(kSize * kSize * 4);
    for (std::uint32_t i = 0; i < kSize * kSize; ++i) for (std::uint32_t c = 0; c < 4; ++c) level[i * 4 + c] = static_cast<float>((i * 5 + c) % 32);
    std::vector<std::uint8_t> bytes(level.size() * 2);
    for (std::size_t i = 0; i < level.size(); ++i) { const std::uint16_t hv = to_half(level[i]); std::memcpy(bytes.data() + i * 2, &hv, 2); }
    std::vector<r::BufferHandle> keep;
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "storage-native");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{tex, r::ResourceState::Common, r::ResourceState::CopyDest, r::TextureRange{0, 1}}};
    cl->barrier(to_copy, {});
    upload(*dev, cl, tex, 0, 0, bytes, 1, keep);
    const r::TextureBarrier to_read[] = {{tex, r::ResourceState::CopyDest, r::ResourceState::ShaderRead, r::TextureRange{0, 1}}, {tex, r::ResourceState::Common, r::ResourceState::ShaderWrite, r::TextureRange{1, 1}}};
    cl->barrier(to_read, {});
    r::ComputePassDesc cp;
    cp.name = "storage-native";
    cl->begin_compute_pass(cp);
    cl->set_pipeline(pipe);
    NativeSeen seen;
    const r::NativeTexture native[] = {{tex, r::ResourceState::ShaderRead}};
    const bool ran = cl->run_native(native, record_native, &seen);
    const bool d3d12 = dev->capabilities().backend == r::Backend::D3D12;
    std::printf("    run_native on %s: %s after %d calls\n", std::string(r::backend_name(dev->capabilities().backend)).c_str(), ran ? "true" : "false", seen.calls);
    JAGE_CHECK(ran == d3d12 && seen.calls == (d3d12 ? 1 : 0));
    if (d3d12) {
        JAGE_CHECK(seen.context.device != nullptr && seen.context.device == dev->native_device() && seen.context.command_list != nullptr);
        JAGE_CHECK(seen.context.textures[0] != nullptr && seen.context.textures[1] == nullptr && seen.context.states[0] != 0);
    } else {
        JAGE_CHECK(dev->native_device() == nullptr);
    }
    constexpr std::uint32_t w = kSize / 2;
    const std::uint32_t pc[4] = {w, w, 0, 0};
    cl->set_pipeline(pipe);
    push(*cl, pc);
    cl->set_parameter_texture(r::BindingKind::Texture, cs.slot("gSrc"), tex, r::TextureRange{0, 1});
    cl->set_parameter_texture(r::BindingKind::StorageTexture, cs.slot("gDst"), tex, r::TextureRange{1, 1});
    cl->dispatch((w + 7) / 8, (w + 7) / 8, 1);
    cl->end_compute_pass();
    const r::TextureBarrier to_copy_out[] = {{tex, r::ResourceState::ShaderRead, r::ResourceState::CopySource, r::TextureRange{0, 1}}, {tex, r::ResourceState::ShaderWrite, r::ResourceState::CopySource, r::TextureRange{1, 1}}};
    cl->barrier(to_copy_out, {});
    cl->end();
    submit_and_wait(*dev, cl);
    const std::vector<std::uint8_t> got = read_back(*dev, tex, 1, 0);
    std::uint32_t wrong = 0;
    for (std::uint32_t y = 0; y < w; ++y)
        for (std::uint32_t x = 0; x < w; ++x)
            for (std::uint32_t c = 0; c < 4; ++c) {
                const auto at = [&](std::uint32_t xx, std::uint32_t yy) { return level[(yy * kSize + xx) * 4 + c]; };
                const float want = (at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1)) * 0.25f;
                std::uint16_t hv;
                std::memcpy(&hv, got.data() + (static_cast<std::size_t>(y) * w + x) * 8 + c * 2, 2);
                if (std::fabs(from_half(hv) - want) > 0.0625f) ++wrong;
            }
    std::printf("    %u of %u values off after the native commands\n", wrong, w * w * 4);
    JAGE_CHECK(wrong == 0);
    for (r::BufferHandle b : keep) dev->destroy(b);
    dev->destroy(tex);
    dev->destroy(pipe);
    dev->destroy_command_list(cl);
    dev->wait_idle();
}

// The null device hands nothing out: run_native answers false without calling and the list records on.
JAGE_TEST(null, run_native_on_the_null_device_answers_false_without_calling) {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    JAGE_CHECK(dev != nullptr && dev->native_device() == nullptr);
    if (!dev) return;
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "null-native");
    cl->begin();
    NativeSeen seen;
    JAGE_CHECK(!cl->run_native({}, record_native, &seen) && seen.calls == 0);
    cl->push_marker("after-native");
    cl->pop_marker();
    cl->end();
    submit_and_wait(*dev, cl);
    dev->destroy_command_list(cl);
}
