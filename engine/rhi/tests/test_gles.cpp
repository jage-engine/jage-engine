// rhi.gles: the OpenGL ES device on its classes with hand-written GLSL ES programs that follow the slots contract (manual 08, "OpenGL ES device").
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <span>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/gles.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#if defined(JAGE_RHI_GLES)
#include <dlfcn.h>

#include "../src/gles/device_gles.hpp"
#include "flat_shader.hpp"
#endif

namespace r = jage::rhi;
namespace g = jage::rhi::gles;

#if defined(JAGE_RHI_GLES)
namespace {

constexpr r::DeviceClass kClasses[] = {r::DeviceClass::Gl31, r::DeviceClass::Gl30};

// The device of `cls`, or null after one line when the driver list caps the driver below `cls` or this machine has no OpenGL ES 3 driver
// (JAGE_REQUIRE_GLES=1 makes the second a failure).
std::unique_ptr<r::Device> make_device(r::DeviceClass cls, std::string_view cache = {}, std::vector<std::string> capabilities_off = {}, bool validation = true) {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Gles;
    dd.prefer_native = false;
    dd.validation = validation;
    dd.device_class = cls;
    dd.pipeline_cache_directory = cache;
    dd.capabilities_off = std::move(capabilities_off);
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev == nullptr && cls != r::DeviceClass::None && jage::test::gles_class_capped(cls, "this case")) return dev;
    if (dev == nullptr) {
        std::string req;
        const bool required = jage::platform::get_env("JAGE_REQUIRE_GLES", req) && req != "0";
        std::printf("    no OpenGL ES 3 driver on this machine: %s\n", required ? "JAGE_REQUIRE_GLES is set, failing" : "skipped");
        JAGE_CHECK(!required);
    }
    return dev;
}
const char* class_name(r::DeviceClass c) { return r::device_class_name(c).data(); }

std::unique_ptr<r::ShaderObject> shader(r::Device& dev, r::ShaderStage stage, std::string_view text, std::span<const r::ShaderBinding> bindings, std::string_view name) {
    r::ShaderDesc sd;
    sd.stage = stage;
    sd.code = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    sd.bindings = bindings;
    sd.name = name;
    return dev.create_shader(sd);
}

// A full-target triangle; the y flip and the depth fixup are what the glsl-es target emits in every vertex stage.
constexpr char kFullVs[] = R"(#version 300 es
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    gl_Position.y = -gl_Position.y;
    gl_Position.z = 2.0 * gl_Position.z - gl_Position.w;
}
)";

struct Target {
    r::Device& dev;
    r::TextureHandle color;
    r::BufferHandle readback;
    std::uint32_t w, h, mips;
    Target(r::Device& d, std::uint32_t width, std::uint32_t height, std::uint32_t mip_count = 1, std::uint32_t extra_usage = 0) : dev(d), w(width), h(height), mips(mip_count) {
        r::TextureDesc td;
        td.width = w;
        td.height = h;
        td.mips = mips;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource | extra_usage;
        td.name = "gles-target";
        color = dev.create_texture(td);
        r::BufferDesc bd;
        bd.size = std::uint64_t{r::texture_copy_pitch(w * 4)} * h;
        bd.memory = r::MemoryKind::Readback;
        bd.usage = r::BufferUsage::CopyDest;
        bd.name = "gles-readback";
        readback = dev.create_buffer(bd);
    }
    ~Target() { dev.destroy(color); dev.destroy(readback); }
    Target(const Target&) = delete;
    Target& operator=(const Target&) = delete;
    // the pixels of `mip`, RGBA8 rows from the top
    std::vector<std::uint8_t> read(std::uint32_t mip = 0) {
        const std::uint32_t mw = std::max(1u, w >> mip), mh = std::max(1u, h >> mip), pitch = r::texture_copy_pitch(mw * 4);
        r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "gles-read");
        cl->begin();
        const r::TextureBarrier tb{color, r::ResourceState::RenderTarget, r::ResourceState::CopySource, r::TextureRange{mip, 1}};
        cl->barrier({&tb, 1}, {});
        r::TextureRegion region;
        region.mip = mip;
        cl->copy_texture_to_buffer(color, region, readback, 0, pitch);
        cl->end();
        r::CommandList* lists[] = {cl};
        dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
        dev.destroy_command_list(cl);
        const auto* bytes = static_cast<const std::uint8_t*>(dev.map(readback));
        std::vector<std::uint8_t> out(std::size_t{mw} * mh * 4);
        for (std::uint32_t y = 0; y < mh; ++y) std::memcpy(out.data() + std::size_t{y} * mw * 4, bytes + std::size_t{y} * pitch, std::size_t{mw} * 4);
        return out;
    }
};

// Records with `fn` into one graphics list, submits it and waits.
template <typename Fn>
void run(r::Device& dev, Fn&& fn) {
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "gles-test");
    cl->begin();
    fn(*cl);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    dev.destroy_command_list(cl);
}

r::RenderPassDesc pass_into(r::TextureHandle color, std::uint32_t mip = 0, std::string_view name = "gles-pass") {
    r::RenderPassDesc rp;
    rp.name = name;
    rp.color_count = 1;
    rp.colors[0].texture = color;
    rp.colors[0].mip = mip;
    rp.colors[0].load = r::LoadOp::Clear;
    for (float& c : rp.colors[0].clear) c = 0.0f;
    return rp;
}

bool near(const std::uint8_t* px, int r0, int g0, int b0, int a0, int tolerance = 1) {
    const int want[4] = {r0, g0, b0, a0};
    for (int i = 0; i < 4; ++i)
        if (px[i] > want[i] + tolerance || px[i] + tolerance < want[i]) return false;
    return true;
}
void print_px(const char* what, const std::uint8_t* px) { std::printf("    %s: %u %u %u %u\n", what, px[0], px[1], px[2], px[3]); }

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
};

r::TextureHandle texture_with(r::Device& dev, r::TextureType type, std::uint32_t w, std::uint32_t h, std::span<const std::uint8_t> rgba, r::BindlessResidency residency, std::string_view name) {
    r::TextureDesc td;
    td.type = type;
    td.width = w;
    td.height = h;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    td.residency = residency;
    td.name = name;
    return dev.create_texture(td, rgba);
}

// The slots program: 10 2D units and 1 cube unit; pixel x samples the handle push[x] through the slot map's 272 entries.
constexpr char kSlotsFs[] = R"(#version 300 es
precision highp float;
precision highp int;
layout(std140) uniform JageSlotMap { uvec4 entries[68]; } gSlotMap;
layout(std140) uniform JagePush { uvec4 h0; uvec4 h1; } gPush;
uniform highp sampler2D gSlots2D[10];
uniform highp samplerCube gSlotsCube[1];
layout(location = 0) out highp vec4 o;
uint entry(uint h) {
    uint e = h < 256u ? h : (h < 65536u ? 256u + (h & 15u) : 272u);
    return e < 272u ? gSlotMap.entries[e >> 2u][e & 3u] : 0u;
}
vec4 slot2d(uint s, vec2 uv) {
    switch (s) {
        case 0u: return texture(gSlots2D[0], uv); case 1u: return texture(gSlots2D[1], uv); case 2u: return texture(gSlots2D[2], uv);
        case 3u: return texture(gSlots2D[3], uv); case 4u: return texture(gSlots2D[4], uv); case 5u: return texture(gSlots2D[5], uv);
        case 6u: return texture(gSlots2D[6], uv); case 7u: return texture(gSlots2D[7], uv); case 8u: return texture(gSlots2D[8], uv);
        default: return texture(gSlots2D[9], uv);
    }
}
vec4 sample2d(uint h, vec2 uv) {
    uint v = entry(h);
    if (v == 0u) return vec4(1.0);
    return slot2d(v - 1u, uv);
}
vec4 samplecube(uint h, vec3 d) {
    uint v = entry(h);
    if (v == 0u) return vec4(1.0);
    return texture(gSlotsCube[0], d);
}
void main() {
    int x = int(gl_FragCoord.x);
    if (x == 0) o = sample2d(gPush.h0.x, vec2(0.5, 0.5));
    else if (x == 1) o = sample2d(gPush.h0.y, vec2(0.5, 0.5));
    else if (x == 2) o = samplecube(gPush.h0.z, vec3(1.0, 0.0, 0.0));
    else if (x == 3) o = sample2d(gPush.h0.w, vec2(0.5, 0.5));
    else o = sample2d(gPush.h1.x, vec2(0.5, 0.5));
}
)";
const r::ShaderBinding kSlotsBindings[] = {
    {"JageSlotMap", r::BindingKind::ConstantBuffer, g::kTableSet, g::kSlotMapBlock, g::kSlotMapBytes, false},
    {"JagePush", r::BindingKind::PushConstants, g::kParameterSet, 0, 32, false},
    {"gSlots2D", r::BindingKind::Texture, g::kTableSet, g::kSlots2D, 10, false},
    {"gSlotsCube", r::BindingKind::Texture, g::kTableSet, g::kSlotsCube, 1, false},
};

struct SlotsScene {
    r::Device& dev;
    std::unique_ptr<r::ShaderObject> vs, fs;
    r::PipelineHandle pipeline;
    r::TextureHandle a, b, cube, material, undeclared;
    std::uint32_t material_at = r::kInvalidBindless;  // the material texture's alias in window 0: a window primary sits in a pool window
    explicit SlotsScene(r::Device& d) : dev(d) {
        vs = shader(dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        fs = shader(dev, r::ShaderStage::Fragment, kSlotsFs, kSlotsBindings, "slots-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.name = "slots";
        pipeline = dev.create_graphics_pipeline(pd);
        const std::uint8_t black_white[] = {0, 0, 0, 255, 255, 255, 255, 255};
        const std::uint8_t green[] = {0, 255, 0, 255}, yellow[] = {255, 255, 0, 255}, red[] = {255, 0, 0, 255};
        std::uint8_t blue6[24];
        for (int i = 0; i < 6; ++i) { blue6[i * 4] = 0; blue6[i * 4 + 1] = 0; blue6[i * 4 + 2] = 255; blue6[i * 4 + 3] = 255; }
        a = texture_with(dev, r::TextureType::Texture2D, 2, 1, black_white, r::BindlessResidency::Global, "slots-a");
        b = texture_with(dev, r::TextureType::Texture2D, 1, 1, green, r::BindlessResidency::Global, "slots-b");
        cube = texture_with(dev, r::TextureType::TextureCube, 1, 1, blue6, r::BindlessResidency::Global, "slots-cube");
        material = texture_with(dev, r::TextureType::Texture2D, 1, 1, yellow, r::BindlessResidency::Window, "slots-material");
        undeclared = texture_with(dev, r::TextureType::Texture2D, 1, 1, red, r::BindlessResidency::Global, "slots-undeclared");
        material_at = dev.bindless_alias(dev.bindless_index(material), 0);
    }
    ~SlotsScene() {
        for (r::TextureHandle t : {a, b, cube, material, undeclared}) dev.destroy(t);
        dev.destroy(pipeline);
    }
    SlotsScene(const SlotsScene&) = delete;
    SlotsScene& operator=(const SlotsScene&) = delete;
    // `draws` draws into `t` declaring `uses`; push: a, b, cube, material, undeclared.
    void draw(r::CommandList& cl, Target& t, std::span<const r::TextureHandle> uses, r::PipelineHandle with = {}, std::uint32_t draws = 1) {
        r::TextureBarrier tb[6];
        std::uint32_t n = 0;
        for (r::TextureHandle h : {a, b, cube, material, undeclared}) tb[n++] = r::TextureBarrier{h, r::ResourceState::CopyDest, r::ResourceState::ShaderRead};
        tb[n++] = r::TextureBarrier{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
        cl.barrier(std::span<const r::TextureBarrier>(tb, n), {});
        cl.use_resources(uses, {});
        cl.begin_render_pass(pass_into(t.color));
        cl.set_pipeline(with.valid() ? with : pipeline);
        cl.set_bindless_window(0, 0);
        const std::uint32_t push[8] = {dev.bindless_index(a), dev.bindless_index(b), dev.bindless_index(cube), material_at, dev.bindless_index(undeclared), 0, 0, 0};
        cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
        for (std::uint32_t i = 0; i < draws; ++i) cl.draw(3, 1, 0, 0);
        cl.end_render_pass();
        const r::TextureBarrier back{t.color, r::ResourceState::RenderTarget, r::ResourceState::RenderTarget};
        cl.barrier({&back, 1}, {});
    }
};

}  // namespace
#endif

JAGE_TEST(gles, classes_report_their_capabilities) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        const r::Capabilities& c = dev->capabilities();
        const r::GlesStats st = r::gles_stats(*dev);
        std::printf("    %s: %s, OpenGL ES %u.%u, compute %d, program binaries %d, timestamps %d\n", class_name(cls), c.device_name.c_str(), st.version_major, st.version_minor, c.compute, c.program_binaries, c.timestamps);
        JAGE_CHECK(c.backend == r::Backend::Gles && c.device_class == cls && c.binding == r::BindingModel::TextureSlots && c.shader_code == r::ShaderCode::GlslEs);
        JAGE_CHECK(c.compute == (cls == r::DeviceClass::Gl31) && c.indirect_draws == (cls == r::DeviceClass::Gl31) && c.texture_gather == (cls == r::DeviceClass::Gl31));
        JAGE_CHECK(!c.base_instance && c.vertex_capture && !c.storage_buffers_graphics && !c.compute_buffers && !c.async_compute && !c.draw_count);
        JAGE_CHECK(c.storage_offset_alignment >= 16 && c.max_storage_range >= (64ull << 20));
        JAGE_CHECK(c.max_storage_range <= c.max_texture_size * 2048ull * 16);
        JAGE_CHECK(c.bindless_global == g::kGlobalHandles && c.table_textures == g::kSlotUnits);
        // EGL may answer a request for 3.0 with a newer context (llvmpipe gives 3.2 to both classes): the class, not the context, sets the capabilities
        JAGE_CHECK(st.version_major == 3 && (cls == r::DeviceClass::Gl30 || st.version_minor >= 1));
        JAGE_CHECK(!dev->supports_format(r::Format::BGRA8Unorm, r::TextureUsage::Sampled) && !dev->supports_format(r::Format::BC7Srgb, r::TextureUsage::Sampled));
        JAGE_CHECK(dev->supports_format(r::Format::RGBA8Unorm, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::SampledLinear));
        JAGE_CHECK(!dev->supports_format(r::Format::RGBA32Uint, r::TextureUsage::Sampled | r::TextureUsage::SampledLinear));
        JAGE_CHECK(dev->supports_format(r::Format::R32Float, r::TextureUsage::Storage) == (cls == r::DeviceClass::Gl31));
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// Row 0 of every image is its top: a quad in the upper half of clip space lands in the first rows the read-back gives.
JAGE_TEST(gles, vertex_buffers_push_blocks_and_orientation) {
#if defined(JAGE_RHI_GLES)
    constexpr char vs_text[] = R"(#version 300 es
layout(location = 0) in vec2 position;
void main() {
    gl_Position = vec4(position, 0.0, 1.0);
    gl_Position.y = -gl_Position.y;
    gl_Position.z = 2.0 * gl_Position.z - gl_Position.w;
}
)";
    constexpr char fs_text[] = R"(#version 300 es
precision highp float;
layout(std140) uniform JagePush { vec4 color; } gPush;
layout(location = 0) out highp vec4 o;
void main() { o = gPush.color; }
)";
    const r::ShaderBinding fs_bindings[] = {{"JagePush", r::BindingKind::PushConstants, g::kParameterSet, 0, 16, false}};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        auto vs = shader(*dev, r::ShaderStage::Vertex, vs_text, {}, "quad-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, fs_text, fs_bindings, "push-fs");
        const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float2, 0, 0, "POSITION", 0}};
        const r::VertexBufferLayout layouts[] = {{8, false, false}};
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.attributes = attrs;
        pd.vertex_buffers = layouts;
        pd.raster.cull = r::CullMode::Back;
        pd.name = "quad";
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        // counter-clockwise in the engine's convention, so back-face culling keeps it
        const float quad[] = {-1, 0, 1, 1, -1, 1, -1, 0, 1, 0, 1, 1};
        r::BufferDesc bd;
        bd.size = sizeof quad;
        bd.usage = r::BufferUsage::Vertex;
        bd.memory = r::MemoryKind::Upload;
        bd.name = "quad";
        const r::BufferHandle vb = dev->create_buffer(bd);
        std::memcpy(dev->map(vb), quad, sizeof quad);
        Target t(*dev, 8, 8);
        run(*dev, [&](r::CommandList& cl) {
            const r::TextureBarrier tb{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
            cl.barrier({&tb, 1}, {});
            cl.begin_render_pass(pass_into(t.color));
            cl.set_pipeline(p);
            cl.set_vertex_buffer(0, vb, 0);
            const float color[4] = {0.0f, 1.0f, 0.0f, 1.0f};
            cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(color), sizeof color));
            cl.draw(6, 1, 0, 0);
            cl.end_render_pass();
        });
        const std::vector<std::uint8_t> px = t.read();
        const std::uint8_t* top = px.data() + (1 * 8 + 4) * 4;
        const std::uint8_t* bottom = px.data() + (6 * 8 + 4) * 4;
        if (!near(top, 0, 255, 0, 255) || !near(bottom, 0, 0, 0, 0)) { print_px("top", top); print_px("bottom", bottom); }
        JAGE_CHECK(near(top, 0, 255, 0, 255));
        JAGE_CHECK(near(bottom, 0, 0, 0, 0));
        dev->destroy(vb);
        dev->destroy(p);
        JAGE_CHECK(dev->gpu_errors() == 0 && dev->lost_reason().empty());
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// Each type's units go to the pass's declared textures in declaration order, then to the window's entries; the slot map gives each its
// ordinal + 1, an undeclared handle reads white, a window holds 16 entries, and each unit binds the sampler set_table_sampler gave its texture.
JAGE_TEST(gles, slots_by_type_and_a_sampler_per_slot) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        JAGE_CHECK(s.pipeline.valid());
        JAGE_CHECK(s.material_at == g::kGlobalHandles);  // window 0's first entry, slot map entry 256
        JAGE_CHECK(g::slot_map_index(s.material_at) == g::kGlobalHandles && g::slot_map_index(dev->bindless_index(s.b)) == dev->bindless_index(s.b));
        Target t(*dev, 5, 1);
        const r::TextureHandle uses[] = {s.a, s.cube, s.b};
        run(*dev, [&](r::CommandList& cl) { s.draw(cl, t, uses); });
        std::vector<std::uint8_t> px = t.read();
        std::printf("    %s:", class_name(cls));
        for (std::size_t i = 0; i < 5; ++i) std::printf(" (%u %u %u %u)", px[i * 4], px[i * 4 + 1], px[i * 4 + 2], px[i * 4 + 3]);
        std::printf("\n");
        JAGE_CHECK(near(px.data(), 128, 128, 128, 255, 2));     // a, linear between its black and white texel
        JAGE_CHECK(near(px.data() + 4, 0, 255, 0, 255));       // b: the second 2D slot, after the cube took its own type's first
        JAGE_CHECK(near(px.data() + 8, 0, 0, 255, 255));       // the cube in the cube slot
        JAGE_CHECK(near(px.data() + 12, 255, 255, 0, 255));    // the window's entry 0 in the 2D unit after the pass's two
        JAGE_CHECK(near(px.data() + 16, 255, 255, 255, 255));  // undeclared: white without a fetch
        // units: records none, 2D at 0..9, cube at 10; a in 2D slot 0, b in 2D slot 1, the material in 2D slot 2
        r::GlesUnit u[16];
        JAGE_CHECK(r::gles_bound_units(*dev, u, 16) == 11);
        JAGE_CHECK(u[0].texture == r::gles_texture_name(*dev, s.a) && u[1].texture == r::gles_texture_name(*dev, s.b) && u[2].texture == r::gles_texture_name(*dev, s.material));
        JAGE_CHECK(u[10].texture == r::gles_texture_name(*dev, s.cube));
        // a nearest sampler for a's table index: the slot binds it, and the same texel reads white
        r::SamplerDesc nd;
        nd.min = nd.mag = nd.mip = r::Filter::Nearest;
        nd.u = nd.v = nd.w = r::AddressMode::ClampToEdge;
        const r::SamplerHandle nearest = dev->create_sampler(nd);
        dev->set_table_sampler(dev->bindless_index(s.a), nearest);
        run(*dev, [&](r::CommandList& cl) { s.draw(cl, t, uses); });
        px = t.read();
        JAGE_CHECK(near(px.data(), 255, 255, 255, 255));
        JAGE_CHECK(r::gles_bound_units(*dev, u, 16) == 11 && u[0].sampler == r::gles_sampler_name(*dev, nearest) && u[1].sampler != u[0].sampler);
        dev->set_table_sampler(dev->bindless_index(s.a), {});
        dev->destroy(nearest);
        // a declared window texture's primary lies in a pool window, not the list's: it is read through its alias, a window entry after the pass reads
        const r::TextureHandle material_first[] = {s.material, s.a};
        run(*dev, [&](r::CommandList& cl) { s.draw(cl, t, material_first); });
        px = t.read();
        JAGE_CHECK(near(px.data() + 12, 255, 255, 0, 255) && near(px.data(), 128, 128, 128, 255, 2) && near(px.data() + 4, 255, 255, 255, 255));
        JAGE_CHECK(r::gles_bound_units(*dev, u, 16) == 11 && u[0].texture == r::gles_texture_name(*dev, s.a) && u[1].texture == r::gles_texture_name(*dev, s.material));
        // a window holds 16 handles: 15 more aliases fill window 0, the next finds no entry there and takes window 1's first, 256 + 16
        std::vector<r::TextureHandle> fill;
        const std::uint8_t grey[] = {9, 9, 9, 255};
        for (int i = 0; i < 16; ++i) fill.push_back(texture_with(*dev, r::TextureType::Texture2D, 1, 1, grey, r::BindlessResidency::Window, "slots-fill"));
        for (int i = 0; i < 15; ++i) JAGE_CHECK(dev->bindless_alias(dev->bindless_index(fill[static_cast<std::size_t>(i)]), 0) == g::kGlobalHandles + 1 + static_cast<std::uint32_t>(i));
        JAGE_CHECK(dev->bindless_free(0) == 0 && dev->bindless_alias(dev->bindless_index(fill[15]), 0) == r::kInvalidBindless);
        JAGE_CHECK(dev->bindless_alias(dev->bindless_index(fill[15]), 1) == g::kGlobalHandles + g::kWindowSlots);
        for (const r::TextureHandle f : fill) dev->destroy(f);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

#if defined(JAGE_RHI_GLES)
// Two 2D units: pixels 0 to 4 sample a, b, the undeclared texture, the material and the undeclared texture through the slot map.
constexpr char kTwoSlotsFs[] = R"(#version 300 es
precision highp float;
precision highp int;
layout(std140) uniform JageSlotMap { uvec4 entries[68]; } gSlotMap;
layout(std140) uniform JagePush { uvec4 h0; uvec4 h1; } gPush;
uniform highp sampler2D gSlots2D[2];
layout(location = 0) out highp vec4 o;
vec4 sample2d(uint h) {
    uint e = h < 256u ? h : (h < 65536u ? 256u + (h & 15u) : 272u);
    uint v = e < 272u ? gSlotMap.entries[e >> 2u][e & 3u] : 0u;
    if (v == 0u) return vec4(1.0);
    return v == 1u ? texture(gSlots2D[0], vec2(0.5)) : texture(gSlots2D[1], vec2(0.5));
}
void main() {
    int x = int(gl_FragCoord.x);
    o = sample2d(x == 0 ? gPush.h0.x : x == 1 ? gPush.h0.y : x == 3 ? gPush.h0.w : gPush.h1.x);
}
)";
const r::ShaderBinding kTwoSlotsBindings[] = {
    {"JageSlotMap", r::BindingKind::ConstantBuffer, g::kTableSet, g::kSlotMapBlock, g::kSlotMapBytes, false},
    {"JagePush", r::BindingKind::PushConstants, g::kParameterSet, 0, 32, false},
    {"gSlots2D", r::BindingKind::Texture, g::kTableSet, g::kSlots2D, 2, false},
};
#endif

// A type that runs out of units refuses the draw with an rhi error: the pass's reads name the pass, a window entry left over names the material.
// The 256 global handles never spill into a window's entries.
JAGE_TEST(gles, slot_limit_refuses_the_draw) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, kTwoSlotsFs, kTwoSlotsBindings, "two-slots-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.name = "two-slots";
        const r::PipelineHandle two = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(two.valid());
        Target t(*dev, 5, 1);
        const auto refused = [&](r::PipelineHandle pipe, std::span<const r::TextureHandle> uses, std::string_view message) {
            const std::uint64_t skipped = r::gles_stats(*dev).draws_skipped;
            RhiErrors errors;
            run(*dev, [&](r::CommandList& cl) { s.draw(cl, t, uses, pipe); });
            if (!errors.has(message)) std::printf("    %s: errors: %s", class_name(cls), errors.text.c_str());
            JAGE_CHECK(message.empty() ? errors.text.empty() : errors.has(message) && std::count(errors.text.begin(), errors.text.end(), '\n') == 1);
            JAGE_CHECK(r::gles_stats(*dev).draws_skipped == skipped + 1);
            const std::vector<std::uint8_t> px = t.read();
            JAGE_CHECK(near(px.data(), 0, 0, 0, 0));  // nothing drawn over the clear
        };
        const r::TextureHandle three[] = {s.a, s.b, s.undeclared};
        refused(two, three, "draw in the pass gles-pass with the pipeline two-slots: 3 2D textures declared with use_resources, the program has 2 2D units");
        const r::TextureHandle two_reads[] = {s.a, s.b};
        refused(two, three, "");
        const auto other = dev->create_graphics_pipeline(pd);
        refused(other, two_reads, "draw in the pass gles-pass with the pipeline two-slots: the texture slots-material (window 0, entry 0) has no 2D unit: 3 2D textures for the pass gles-pass and its window, the program has 2 2D units");
        dev->destroy(other);
        // one pass read and the window's entry fit: a in unit 0, the material in unit 1, b undeclared reads white
        const r::TextureHandle one[] = {s.a};
        RhiErrors none;
        run(*dev, [&](r::CommandList& cl) { s.draw(cl, t, one, two); });
        JAGE_CHECK(none.text.empty());
        const std::vector<std::uint8_t> px = t.read();
        JAGE_CHECK(near(px.data(), 128, 128, 128, 255, 2) && near(px.data() + 4, 255, 255, 255, 255) && near(px.data() + 12, 255, 255, 0, 255));
        r::GlesUnit u[4];
        JAGE_CHECK(r::gles_bound_units(*dev, u, 4) == 2 && u[0].texture == r::gles_texture_name(*dev, s.a) && u[1].texture == r::gles_texture_name(*dev, s.material));
        // the global range holds 256 handles; the next global texture gets no index rather than a window entry
        std::vector<r::TextureHandle> globals;
        const std::uint8_t grey[] = {9, 9, 9, 255};
        while (dev->bindless_free(r::kBindlessGlobalWindow) > 0) globals.push_back(texture_with(*dev, r::TextureType::Texture2D, 1, 1, grey, r::BindlessResidency::Global, "slots-global"));
        {
            RhiErrors full;
            globals.push_back(texture_with(*dev, r::TextureType::Texture2D, 1, 1, grey, r::BindlessResidency::Global, "slots-spill"));
            JAGE_CHECK(dev->bindless_index(globals.back()) == r::kInvalidBindless);
            JAGE_CHECK(full.has("no bindless index for the texture slots-spill: the 256 global handles are taken"));
        }
        for (const r::TextureHandle h : globals) dev->destroy(h);
        dev->destroy(two);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A window entry made between the record and the submit that leaves a texture without a unit refuses the draw at the submit, by name.
JAGE_TEST(gles, a_window_texture_made_before_the_submit_without_a_unit_is_refused_by_name) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, kTwoSlotsFs, kTwoSlotsBindings, "two-slots-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.name = "two-slots";
        const r::PipelineHandle two = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(two.valid());
        Target t(*dev, 5, 1);
        const std::uint64_t skipped = r::gles_stats(*dev).draws_skipped;
        RhiErrors errors;
        r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "gles-test");
        cl->begin();
        const r::TextureHandle one[] = {s.a};
        s.draw(*cl, t, one, two);
        cl->end();
        JAGE_CHECK(errors.text.empty());
        const std::uint8_t cyan[] = {0, 255, 255, 255};
        const r::TextureHandle late = texture_with(*dev, r::TextureType::Texture2D, 1, 1, cyan, r::BindlessResidency::Window, "slots-late");
        JAGE_CHECK(dev->bindless_alias(dev->bindless_index(late), 0) != r::kInvalidBindless);
        r::CommandList* lists[] = {cl};
        dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
        dev->destroy_command_list(cl);
        if (!errors.has(") has no 2D unit at the submit: 3 2D textures for the pass and its window, the program has 2 2D units")) std::printf("    %s: errors: %s", class_name(cls), errors.text.c_str());
        JAGE_CHECK(errors.has("OpenGL ES: a draw with the pipeline two-slots: the texture slots-late (window 0, entry ") || errors.has("OpenGL ES: a draw with the pipeline two-slots: the texture slots-material (window 0, entry "));
        JAGE_CHECK(errors.has(") has no 2D unit at the submit: 3 2D textures for the pass and its window, the program has 2 2D units") && std::count(errors.text.begin(), errors.text.end(), '\n') == 1);
        JAGE_CHECK(r::gles_stats(*dev).draws_skipped == skipped + 1);
        const std::vector<std::uint8_t> px = t.read();
        JAGE_CHECK(near(px.data(), 0, 0, 0, 0));  // nothing drawn over the clear
        dev->destroy(late);
        dev->destroy(two);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A texture sampled through a slot or a parameter range that holds the attached mip is refused; mip 0 read into mip 1 is not, also when an
// earlier list left mip 1 readable, and per-mip read barriers leave every mip they moved readable.
JAGE_TEST(gles, feedback_loop_refused_and_mip_chains_allowed) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 8, 1, 2, r::TextureUsage::Sampled | r::TextureUsage::Bindless);
        Target other(*dev, 1, 1);
        const auto fill = [&](std::uint32_t mip, float red, float green) {
            r::RenderPassDesc rp = pass_into(t.color, mip, "fill");
            rp.colors[0].clear[0] = red;
            rp.colors[0].clear[1] = green;
            rp.colors[0].clear[3] = 1.0f;
            run(*dev, [&](r::CommandList& cl) {
                const r::TextureBarrier tb{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget, r::TextureRange{mip, 1}};
                cl.barrier({&tb, 1}, {});
                cl.begin_render_pass(rp);
                cl.end_render_pass();
            });
        };
        fill(0, 1.0f, 0.0f);
        const std::uint32_t index = dev->bindless_index(t.color);
        constexpr char fs_text[] = R"(#version 300 es
precision highp float;
precision highp int;
layout(std140) uniform JageSlotMap { uvec4 entries[68]; } gSlotMap;
layout(std140) uniform JagePush { uvec4 h; } gPush;
uniform highp sampler2D gSlots2D[9];
layout(location = 0) out highp vec4 o;
void main() {
    uint v = gSlotMap.entries[gPush.h.x >> 2u][gPush.h.x & 3u];
    o = v == 1u ? textureLod(gSlots2D[0], vec2(0.5), float(gPush.h.y)) : vec4(0.0, 0.0, 1.0, 1.0);
}
)";
        const r::ShaderBinding fs_bindings[] = {{"JageSlotMap", r::BindingKind::ConstantBuffer, g::kTableSet, g::kSlotMapBlock, g::kSlotMapBytes, false},
                                                {"JagePush", r::BindingKind::PushConstants, g::kParameterSet, 0, 16, false},
                                                {"gSlots2D", r::BindingKind::Texture, g::kTableSet, g::kSlots2D, 9, false}};
        constexpr char param_fs_text[] = R"(#version 300 es
precision highp float;
uniform highp sampler2D gParam;
layout(location = 0) out highp vec4 o;
void main() { o = textureLod(gParam, vec2(0.5), 0.0); }
)";
        const r::ShaderBinding param_bindings[] = {{"gParam", r::BindingKind::Texture, g::kParameterSet, 0, 1, false}};
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, fs_text, fs_bindings, "feedback-fs");
        auto param_fs = shader(*dev, r::ShaderStage::Fragment, param_fs_text, param_bindings, "param-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        pd.fragment = param_fs.get();
        const r::PipelineHandle param = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid() && param.valid());
        const auto record = [&](r::CommandList& cl, r::TextureHandle into, std::uint32_t mip, std::uint32_t lod) {
            cl.use_resources({&t.color, 1}, {});
            r::RenderPassDesc rp = pass_into(into, mip, "sample-self");
            rp.colors[0].load = r::LoadOp::Load;
            cl.begin_render_pass(rp);
            cl.set_pipeline(p);
            const std::uint32_t push[4] = {index, lod, 0, 0};
            cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            cl.draw(3, 1, 0, 0);
            cl.end_render_pass();
        };
        RhiErrors self;
        run(*dev, [&](r::CommandList& cl) { record(cl, t.color, 0, 0); });
        JAGE_CHECK(self.has("draw in the pass sample-self: the texture gles-target is sampled and an attachment of the pass (a feedback loop)"));
        // mip 0 read while mip 1 is the target: the levels hold mip 0 only, so a read at LOD 1 still gets mip 0's red
        const auto chain = [&](r::CommandList& cl, const std::function<void(r::CommandList&)>& body) {
            const r::TextureBarrier tb[] = {{t.color, r::ResourceState::RenderTarget, r::ResourceState::ShaderRead, r::TextureRange{0, 1}},
                                            {t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget, r::TextureRange{1, 1}}};
            cl.barrier(tb, {});
            body(cl);
            const r::TextureBarrier back{t.color, r::ResourceState::ShaderRead, r::ResourceState::RenderTarget, r::TextureRange{0, 1}};
            cl.barrier({&back, 1}, {});
        };
        {
            RhiErrors none;
            run(*dev, [&](r::CommandList& cl) { chain(cl, [&](r::CommandList& c) { record(c, t.color, 1, 1); }); });
            JAGE_CHECK(none.text.empty());
        }
        const std::vector<std::uint8_t> mip1 = t.read(1);
        if (!near(mip1.data(), 255, 0, 0, 255)) print_px("mip 1", mip1.data());
        JAGE_CHECK(near(mip1.data(), 255, 0, 0, 255));
        // a parameter texture binds its own range: all mips holds the attached mip 1 and is refused, mip 0 alone is not
        const auto param_draw = [&](r::CommandList& cl, const r::TextureRange& range) {
            r::RenderPassDesc rp = pass_into(t.color, 1, "param-self");
            rp.colors[0].load = r::LoadOp::Load;
            cl.begin_render_pass(rp);
            cl.set_pipeline(param);
            cl.set_parameter_texture(r::BindingKind::Texture, 0, t.color, range);
            cl.draw(3, 1, 0, 0);
            cl.end_render_pass();
        };
        {
            RhiErrors loop;
            run(*dev, [&](r::CommandList& cl) { chain(cl, [&](r::CommandList& c) { param_draw(c, r::TextureRange{}); }); });
            JAGE_CHECK(loop.has("draw in the pass param-self: the texture gles-target is sampled and an attachment of the pass (a feedback loop)"));
            RhiErrors none;
            run(*dev, [&](r::CommandList& cl) { chain(cl, [&](r::CommandList& c) { param_draw(c, r::TextureRange{0, 1}); }); });
            JAGE_CHECK(none.text.empty());
        }
        // mip 1 green, then two read barriers, one a mip: the levels span both, so LOD 0 reads red and LOD 1 green
        fill(1, 0.0f, 1.0f);
        for (const std::uint32_t lod : {0u, 1u}) {
            run(*dev, [&](r::CommandList& cl) {
                const r::TextureBarrier to_read0{t.color, r::ResourceState::RenderTarget, r::ResourceState::ShaderRead, r::TextureRange{0, 1}};
                const r::TextureBarrier to_read1{t.color, r::ResourceState::RenderTarget, r::ResourceState::ShaderRead, r::TextureRange{1, 1}};
                cl.barrier({&to_read0, 1}, {});
                cl.barrier({&to_read1, 1}, {});
                const r::TextureBarrier ob{other.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
                cl.barrier({&ob, 1}, {});
                record(cl, other.color, 0, lod);
                const r::TextureBarrier back{t.color, r::ResourceState::ShaderRead, r::ResourceState::RenderTarget};
                cl.barrier({&back, 1}, {});
            });
            const std::vector<std::uint8_t> px = other.read();
            const bool ok = lod == 0 ? near(px.data(), 255, 0, 0, 255) : near(px.data(), 0, 255, 0, 255);
            if (!ok) print_px(lod == 0 ? "LOD 0 after the chain" : "LOD 1 after the chain", px.data());
            JAGE_CHECK(ok);
        }
        // a second frame of the chain: an earlier list left mips 0 and 1 readable, mip 1 leaving for RenderTarget leaves the levels too
        run(*dev, [&](r::CommandList& cl) {
            const r::TextureBarrier both{t.color, r::ResourceState::RenderTarget, r::ResourceState::ShaderRead};
            cl.barrier({&both, 1}, {});
        });
        {
            RhiErrors none;
            run(*dev, [&](r::CommandList& cl) { chain(cl, [&](r::CommandList& c) { record(c, t.color, 1, 1); }); });
            JAGE_CHECK(none.text.empty());
        }
        const std::vector<std::uint8_t> second = t.read(1);
        if (!near(second.data(), 255, 0, 0, 255)) print_px("mip 1 in the second frame", second.data());
        JAGE_CHECK(near(second.data(), 255, 0, 0, 255));
        dev->destroy(p);
        dev->destroy(param);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

JAGE_TEST(gles, first_instance_is_refused) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 5, 1);
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        RhiErrors refused;
        run(*dev, [&](r::CommandList& cl) {
            const r::TextureBarrier tb{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
            cl.barrier({&tb, 1}, {});
            cl.begin_render_pass(pass_into(t.color));
            cl.set_pipeline(s.pipeline);
            const std::uint32_t push[8] = {};
            cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            cl.draw(3, 1, 0, 1);
            cl.draw(3, 1, 0, 0);
            cl.end_render_pass();
        });
        JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
        JAGE_CHECK(refused.has("draw: first_instance 1 on a device without base instance (Capabilities::base_instance)"));
        const std::vector<std::uint8_t> px = t.read();
        JAGE_CHECK(near(px.data() + 16, 255, 255, 255, 255));  // the second draw ran
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A device stores the driver's program binaries on pipeline_cache_flush; a second device in the same folder links from them.
JAGE_TEST(gles, program_binaries_round_trip) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        const jage::test::TempDir dir("gles-binaries");
        std::uint64_t linked = 0;
        {
            std::unique_ptr<r::Device> dev = make_device(cls, dir.path());
            if (dev == nullptr) return;
            if (!dev->capabilities().program_binaries) { std::printf("    %s: GL_NUM_PROGRAM_BINARY_FORMATS is 0: skipped\n", class_name(cls)); continue; }
            SlotsScene s(*dev);
            JAGE_CHECK(s.pipeline.valid());
            const r::GlesStats st = r::gles_stats(*dev);
            linked = st.programs_linked;
            JAGE_CHECK(linked >= 1);
            // a link from text spends time in each step of its split
            JAGE_CHECK(st.link_compile_ns > 0 && st.link_link_ns > 0 && st.link_binary_ns > 0 && st.link_adopt_ns > 0);
            dev->pipeline_cache_flush();
        }
        std::unique_ptr<r::Device> dev = make_device(cls, dir.path());
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return;
        const r::GlesStats before = r::gles_stats(*dev);
        SlotsScene s(*dev);
        JAGE_CHECK(s.pipeline.valid());
        const r::GlesStats after = r::gles_stats(*dev);
        std::printf("    %s: linked %llu from text, then %llu from binaries, %llu refused\n", class_name(cls), static_cast<unsigned long long>(linked),
                    static_cast<unsigned long long>(after.programs_from_binary - before.programs_from_binary), static_cast<unsigned long long>(after.binaries_refused));
        JAGE_CHECK(after.programs_from_binary == before.programs_from_binary + 1 && after.programs_linked == before.programs_linked);
        // a program from a binary compiles no stage and retrieves no binary
        JAGE_CHECK(after.link_compile_ns == before.link_compile_ns && after.link_binary_ns == before.link_binary_ns && after.link_link_ns > before.link_link_ns);
        Target t(*dev, 5, 1);
        const r::TextureHandle uses[] = {s.a, s.cube, s.b};
        run(*dev, [&](r::CommandList& cl) { s.draw(cl, t, uses); });
        const std::vector<std::uint8_t> px = t.read();
        JAGE_CHECK(near(px.data() + 4, 0, 255, 0, 255) && near(px.data() + 12, 255, 255, 0, 255));  // the binary program draws as the linked one
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// The driver list's off row program_binaries: the device loads no stored binary, retrieves none and writes no archive.
JAGE_TEST(gles, a_program_binaries_off_row_loads_retrieves_and_stores_no_binary) {
#if defined(JAGE_RHI_GLES)
    const auto files = [](const std::string& dir) {
        std::vector<jage::platform::FileInfo> list;
        (void)jage::platform::list_directory(dir, list);
        std::vector<std::string> names;
        for (const jage::platform::FileInfo& f : list) names.push_back(f.name + ":" + std::to_string(f.size) + ":" + std::to_string(f.modified_ns));
        return names;
    };
    for (const r::DeviceClass cls : kClasses) {
        const jage::test::TempDir dir("gles-binaries-off");
        {
            std::unique_ptr<r::Device> dev = make_device(cls, dir.path());
            if (dev == nullptr) return;
            if (!dev->capabilities().program_binaries) { std::printf("    %s: GL_NUM_PROGRAM_BINARY_FORMATS is 0: skipped\n", class_name(cls)); continue; }
            SlotsScene s(*dev);
            JAGE_CHECK(s.pipeline.valid());
            dev->pipeline_cache_flush();
        }
        const std::vector<std::string> stored = files(std::string(dir.path()));
        JAGE_CHECK(!stored.empty());
        std::unique_ptr<r::Device> dev = make_device(cls, dir.path(), {"program_binaries"});
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        JAGE_CHECK(s.pipeline.valid());
        dev->pipeline_cache_flush();
        const r::GlesStats st = r::gles_stats(*dev);
        std::printf("    %s: with program_binaries off, %llu from binaries, %llu linked, binary retrieval %lld ns, files %zu before and %zu after\n", class_name(cls),
                    static_cast<unsigned long long>(st.programs_from_binary), static_cast<unsigned long long>(st.programs_linked), static_cast<long long>(st.link_binary_ns), stored.size(),
                    files(std::string(dir.path())).size());
        JAGE_CHECK(!dev->capabilities().program_binaries && st.programs_from_binary == 0 && st.programs_linked >= 1 && st.binaries_refused == 0 && st.link_binary_ns == 0);
        JAGE_CHECK(files(std::string(dir.path())) == stored);
        Target t(*dev, 5, 1);
        const r::TextureHandle uses[] = {s.a, s.cube, s.b};
        run(*dev, [&](r::CommandList& cl) { s.draw(cl, t, uses); });
        const std::vector<std::uint8_t> px = t.read();
        JAGE_CHECK(near(px.data() + 4, 0, 255, 0, 255) && near(px.data() + 12, 255, 255, 0, 255));
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// Two swapchains on pbuffers, each with its own image: the present blit turns row 0 of the image into the surface's top row, and a pbuffer
// takes no present time (a pbuffer has no consumer for it, and Android 7's EGL dereferences the window a pbuffer lacks).
JAGE_TEST(gles, a_second_swapchain_with_a_present_time) {
#if defined(JAGE_RHI_GLES)
    constexpr char half_fs[] = R"(#version 300 es
precision highp float;
layout(location = 0) out highp vec4 o;
void main() { o = gl_FragCoord.y < 8.0 ? vec4(0.0, 1.0, 0.0, 1.0) : vec4(1.0, 0.0, 0.0, 1.0); }
)";
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, half_fs, {}, "half-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.name = "half";
        const r::PipelineHandle half = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(half.valid());
        r::SwapchainDesc sd;
        sd.headless = true;
        sd.width = 32;
        sd.height = 16;
        sd.format = r::Format::RGBA8Unorm;
        const r::SwapchainHandle first = dev->create_swapchain(sd);
        sd.width = 16;
        const r::SwapchainHandle second = dev->create_swapchain(sd);
        JAGE_CHECK(first.valid() && second.valid());
        for (int frame = 0; frame < 3; ++frame) {
            dev->begin_frame();
            const r::TextureHandle a = dev->acquire_image(first), b = dev->acquire_image(second);
            JAGE_CHECK(a.valid() && b.valid() && !(a == b));
            run(*dev, [&](r::CommandList& cl) {
                for (const r::TextureHandle img : {a, b}) {
                    const r::TextureBarrier tb{img, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
                    cl.barrier({&tb, 1}, {});
                    r::RenderPassDesc rp = pass_into(img);
                    rp.colors[0].clear[2] = 1.0f;
                    rp.colors[0].clear[3] = 1.0f;
                    cl.begin_render_pass(rp);
                    if (img == a) {
                        cl.set_pipeline(half);
                        cl.draw(3, 1, 0, 0);
                    }
                    cl.end_render_pass();
                }
            });
            JAGE_CHECK(!dev->set_present_time(second, 1000000LL * (frame + 1)));
            dev->present(first);
            dev->present(second);
            dev->end_frame();
        }
        dev->wait_idle();
        JAGE_CHECK(dev->lost_reason().empty() && dev->gpu_errors() == 0);
        std::vector<std::uint8_t> px;
        std::uint32_t w = 0, h = 0;
        JAGE_CHECK(r::gles_swapchain_pixels(*dev, first, px, w, h) && w == 32 && h == 16);
        if (px.size() == std::size_t{32} * 16 * 4) {
            const std::uint8_t* top = px.data() + (1 * 32 + 5) * 4;
            const std::uint8_t* bottom = px.data() + (14 * 32 + 5) * 4;
            if (!near(top, 0, 255, 0, 255) || !near(bottom, 255, 0, 0, 255)) { print_px("surface top", top); print_px("surface bottom", bottom); }
            JAGE_CHECK(near(top, 0, 255, 0, 255) && near(bottom, 255, 0, 0, 255));  // the image's top rows are the surface's top rows
        }
        JAGE_CHECK(r::gles_swapchain_pixels(*dev, second, px, w, h) && w == 16 && h == 16 && px.size() == std::size_t{16} * 16 * 4);
        if (px.size() == std::size_t{16} * 16 * 4) JAGE_CHECK(near(px.data(), 0, 0, 255, 255) && near(px.data() + px.size() - 4, 0, 0, 255, 255));
        dev->resize_swapchain(second, 24, 24);
        JAGE_CHECK(dev->texture_desc(dev->acquire_image(second)).width == 24);
        dev->destroy_swapchain(first);
        dev->destroy_swapchain(second);
        dev->destroy(half);
        dev->wait_idle();
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// The vertex stage's named outputs stored interleaved into a buffer; devices without vertex capture refuse the pipeline and the call.
// A driver may give a stored binary back without its captured outputs: such a capture program is linked from its text again and captures.
JAGE_TEST(gles, a_capture_program_whose_binary_lost_its_outputs_links_from_text) {
#if defined(JAGE_RHI_GLES)
    constexpr char vs_text[] = R"(#version 300 es
out vec4 jage_var_0;
void main() {
    jage_var_0 = vec4(float(gl_VertexID), 1.0, 2.0, 3.0);
    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
}
)";
    const std::string_view outputs[] = {"jage_var_0"};
    for (const r::DeviceClass cls : kClasses) {
        const jage::test::TempDir dir("gles-capture-binaries");
        const auto make = [&](r::Device& dev, std::unique_ptr<r::ShaderObject>& vs) {
            vs = shader(dev, r::ShaderStage::Vertex, vs_text, {}, "capture-binary-vs");
            r::GraphicsPipelineDesc pd;
            pd.vertex = vs.get();
            pd.capture_outputs = outputs;
            pd.name = "capture-binary";
            return dev.create_graphics_pipeline(pd);
        };
        {
            std::unique_ptr<r::Device> dev = make_device(cls, dir.path());
            if (dev == nullptr) return;
            if (!dev->capabilities().program_binaries) { std::printf("    %s: GL_NUM_PROGRAM_BINARY_FORMATS is 0: skipped\n", class_name(cls)); continue; }
            std::unique_ptr<r::ShaderObject> vs;
            const r::PipelineHandle p = make(*dev, vs);
            JAGE_CHECK(p.valid());
            dev->destroy(p);
            dev->pipeline_cache_flush();
        }
        JAGE_CHECK(jage::platform::set_env("JAGE_GLES_BINARY_DROPS_CAPTURE", "1"));
        std::unique_ptr<r::Device> dev = make_device(cls, dir.path());
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) { (void)jage::platform::unset_env("JAGE_GLES_BINARY_DROPS_CAPTURE"); return; }
        const r::GlesStats before = r::gles_stats(*dev);
        std::unique_ptr<r::ShaderObject> vs;
        const r::PipelineHandle p = make(*dev, vs);
        const r::GlesStats after = r::gles_stats(*dev);
        JAGE_CHECK(jage::platform::unset_env("JAGE_GLES_BINARY_DROPS_CAPTURE"));
        std::printf("    %s: %llu binaries refused, %llu without their outputs, %llu linked from text\n", class_name(cls), static_cast<unsigned long long>(after.binaries_refused - before.binaries_refused),
                    static_cast<unsigned long long>(after.capture_relinked - before.capture_relinked), static_cast<unsigned long long>(after.programs_linked - before.programs_linked));
        JAGE_CHECK(p.valid() && after.capture_relinked == before.capture_relinked + 1 && after.binaries_refused == before.binaries_refused + 1 && after.programs_linked == before.programs_linked + 1);
        r::BufferDesc out;
        out.size = 3 * 16;
        out.usage = r::BufferUsage::Vertex | r::BufferUsage::CopySource;
        out.name = "capture-binary-out";
        const r::BufferHandle ob = dev->create_buffer(out);
        r::BufferDesc rb;
        rb.size = out.size;
        rb.memory = r::MemoryKind::Readback;
        rb.usage = r::BufferUsage::CopyDest;
        const r::BufferHandle readback = dev->create_buffer(rb);
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        run(*dev, [&](r::CommandList& cl) {
            JAGE_CHECK(cl.capture_vertices(p, {}, ob, 0, 0, 3));
            const r::BufferBarrier bb{ob, r::ResourceState::Common, r::ResourceState::CopySource};
            cl.barrier({}, {&bb, 1});
            cl.copy_buffer(ob, 0, readback, 0, out.size);
        });
        const auto* got = static_cast<const float*>(dev->map(readback));
        JAGE_CHECK(jage::core::diagnostic_counts().error == errors && got[4] == 1.0f && got[5] == 1.0f && got[11] == 3.0f);
        for (const r::BufferHandle b : {ob, readback}) dev->destroy(b);
        dev->destroy(p);
    }
#endif
}

JAGE_TEST(gles, vertex_capture_stores_named_outputs) {
    {
        r::DeviceDesc nd;
        nd.prefer_native = false;
        std::unique_ptr<r::Device> null_dev = r::create_device(nd);
        JAGE_CHECK(null_dev != nullptr && !null_dev->capabilities().vertex_capture);
        const std::uint8_t code[] = {1, 2, 3, 4};
        r::ShaderDesc sd;
        sd.code = code;
        sd.code_hash = 7;
        auto vs = null_dev->create_shader(sd);
        const std::string_view outputs[] = {"jage_capture_pos"};
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.capture_outputs = outputs;
        std::uint64_t errors = jage::core::diagnostic_counts().error;
        JAGE_CHECK(!null_dev->create_graphics_pipeline(pd).valid());
        JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
        r::CommandList* cl = null_dev->create_command_list(r::QueueType::Graphics, "capture");
        cl->begin();
        errors = jage::core::diagnostic_counts().error;
        JAGE_CHECK(!cl->capture_vertices({}, {}, {}, 0, 0, 1));
        JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
        cl->end();
        null_dev->destroy_command_list(cl);
    }
#if defined(JAGE_RHI_GLES)
    constexpr char vs_text[] = R"(#version 300 es
layout(location = 0) in vec3 position;
layout(std140) uniform JagePush { vec4 offset; } gPush;
out vec3 jage_capture_pos;
out float jage_capture_w;
void main() {
    jage_capture_pos = position * 2.0 + gPush.offset.xyz;
    jage_capture_w = float(gl_VertexID);
    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
}
)";
    const r::ShaderBinding vs_bindings[] = {{"JagePush", r::BindingKind::PushConstants, g::kParameterSet, 0, 16, false}};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        auto vs = shader(*dev, r::ShaderStage::Vertex, vs_text, vs_bindings, "capture-vs");
        const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
        const r::VertexBufferLayout layouts[] = {{12, false, false}};
        const std::string_view outputs[] = {"jage_capture_pos", "jage_capture_w"};
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.attributes = attrs;
        pd.vertex_buffers = layouts;
        pd.capture_outputs = outputs;
        pd.name = "capture";
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        float positions[15];
        for (int i = 0; i < 15; ++i) positions[i] = static_cast<float>(i);
        r::BufferDesc in;
        in.size = sizeof positions;
        in.usage = r::BufferUsage::Vertex;
        in.name = "capture-in";
        const r::BufferHandle vb = dev->create_buffer(in, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(positions), sizeof positions));
        r::BufferDesc out;
        out.size = 4 * 16;
        out.usage = r::BufferUsage::Vertex | r::BufferUsage::CopySource;
        out.name = "capture-out";
        const r::BufferHandle ob = dev->create_buffer(out);
        r::BufferDesc rb;
        rb.size = out.size;
        rb.memory = r::MemoryKind::Readback;
        rb.usage = r::BufferUsage::CopyDest;
        const r::BufferHandle readback = dev->create_buffer(rb);
        run(*dev, [&](r::CommandList& cl) {
            const float offset[4] = {0.5f, 0.25f, 0.125f, 0.0f};
            cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(offset), sizeof offset));
            JAGE_CHECK(cl.capture_vertices(p, {&vb, 1}, ob, 0, 1, 4));
            const r::BufferBarrier bb{ob, r::ResourceState::Common, r::ResourceState::CopySource};
            cl.barrier({}, {&bb, 1});
            cl.copy_buffer(ob, 0, readback, 0, out.size);
        });
        const auto* got = static_cast<const float*>(dev->map(readback));
        bool ok = true;
        for (int v = 0; v < 4; ++v) {
            const int src = v + 1;
            const float want[4] = {positions[src * 3] * 2 + 0.5f, positions[src * 3 + 1] * 2 + 0.25f, positions[src * 3 + 2] * 2 + 0.125f, static_cast<float>(src)};
            for (int c = 0; c < 4; ++c) ok = ok && got[v * 4 + c] == want[c];
        }
        if (!ok) std::printf("    %s: captured %g %g %g %g ...\n", class_name(cls), static_cast<double>(got[0]), static_cast<double>(got[1]), static_cast<double>(got[2]), static_cast<double>(got[3]));
        JAGE_CHECK(ok);
        // the framebuffer changes only where the work does: a run of captures binds its framebuffer once, a pass binds its own once and keeps it after
        Target t(*dev, 2, 2);
        const auto captures = [&](r::CommandList& cl, int n) {
            for (int i = 0; i < n; ++i) JAGE_CHECK(cl.capture_vertices(p, {&vb, 1}, ob, 0, 1, 4));
        };
        const std::uint64_t binds_before = r::gles_stats(*dev).framebuffer_binds;
        run(*dev, [&](r::CommandList& cl) {
            captures(cl, 8);
            for (int pass = 0; pass < 3; ++pass) {
                const r::TextureBarrier tb{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
                cl.barrier({&tb, 1}, {});
                cl.begin_render_pass(pass_into(t.color));
                cl.end_render_pass();
                captures(cl, 2);
            }
        });
        const std::uint64_t binds = r::gles_stats(*dev).framebuffer_binds - binds_before;
        std::printf("    %s: 14 captures in 4 runs around 3 passes, %llu framebuffer binds\n", class_name(cls), static_cast<unsigned long long>(binds));
        JAGE_CHECK(binds <= 3 + 4);
        for (const r::BufferHandle b : {vb, ob, readback}) dev->destroy(b);
        dev->destroy(p);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#endif
}

// Storage buffers a fragment stage reads arrive through the record textures: the largest in its own (unit 0), the rest packed (unit 1).
JAGE_TEST(gles, storage_buffers_reach_draws_as_records) {
#if defined(JAGE_RHI_GLES)
    constexpr char fs_text[] = R"(#version 300 es
precision highp float;
precision highp int;
uniform highp usampler2D gRecords[2];
layout(std140) uniform JageRecordMap { uvec4 slots[12]; } gRecordMap;
layout(location = 0) out highp vec4 o;
uvec4 record(uint slot, uint texel) {
    uvec4 m = gRecordMap.slots[slot];
    uint t = m.y + texel;
    ivec2 c = ivec2(int(t % 2048u), int(t / 2048u));
    return m.x == 0u ? texelFetch(gRecords[0], c, 0) : texelFetch(gRecords[1], c, 0);
}
void main() { o = vec4(record(0u, 1u).xyz + record(1u, 0u).xyz, 255u) / 255.0; }
)";
    const r::ShaderBinding fs_bindings[] = {{"gRecords", r::BindingKind::Texture, g::kTableSet, g::kRecords, 2, false},
                                            {"JageRecordMap", r::BindingKind::ConstantBuffer, g::kTableSet, g::kRecordMapBlock, g::kRecordMapBytes, false},
                                            {"gBig", r::BindingKind::StorageBuffer, g::kParameterSet, 0, 0, false},
                                            {"gSmall", r::BindingKind::StorageBuffer, g::kParameterSet, 1, 0, false}};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, fs_text, fs_bindings, "records-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        std::uint32_t big[64] = {};
        big[4] = 255;  // texel 1: red, at byte 16 of the bound range
        std::uint32_t small[8] = {0, 0, 200, 0};
        r::BufferDesc bd;
        bd.size = sizeof big;
        bd.usage = r::BufferUsage::Storage;
        bd.name = "records-big";
        const r::BufferHandle b0 = dev->create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(big), sizeof big));
        bd.size = sizeof small;
        bd.name = "records-small";
        const r::BufferHandle b1 = dev->create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(small), sizeof small));
        r::BufferDesc ud;
        ud.size = sizeof small;
        ud.memory = r::MemoryKind::Upload;
        ud.usage = r::BufferUsage::CopySource;
        const r::BufferHandle up = dev->create_buffer(ud);
        Target t(*dev, 2, 2);
        const auto draw_with = [&](r::CommandList& cl, r::BufferHandle slot0, r::BufferHandle slot1, std::uint64_t offset = 0) {
            const r::TextureBarrier tb{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
            cl.barrier({&tb, 1}, {});
            cl.begin_render_pass(pass_into(t.color));
            cl.set_pipeline(p);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, slot0, offset);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 1, slot1, 0);
            cl.draw(3, 1, 0, 0);
            cl.end_render_pass();
        };
        const auto draw = [&](r::CommandList& cl) { draw_with(cl, b0, b1); };
        run(*dev, draw);
        std::vector<std::uint8_t> px = t.read();
        if (!near(px.data(), 255, 0, 200, 255)) print_px("records", px.data());
        JAGE_CHECK(near(px.data(), 255, 0, 200, 255));
        // the small buffer rewritten by a copy from an Upload buffer: its new bytes reach the next draw
        const std::uint32_t next[8] = {0, 90, 0, 0};
        std::memcpy(dev->map(up), next, sizeof next);
        run(*dev, [&](r::CommandList& cl) {
            cl.copy_buffer(up, 0, b1, 0, sizeof next);
            draw(cl);
        });
        px = t.read();
        if (!near(px.data(), 255, 90, 0, 255)) print_px("records after the copy", px.data());
        JAGE_CHECK(near(px.data(), 255, 90, 0, 255));
        JAGE_CHECK(r::gles_stats(*dev).record_bytes > 0);
        // two draws of one submit read the packed buffer at offsets 0 and 16: it is packed once, each draw reads its own texel
        const std::uint32_t two[8] = {0, 0, 200, 0, 0, 70, 0, 0};
        std::memcpy(dev->map(up), two, sizeof two);
        Target t2(*dev, 2, 2);
        const auto draw_at = [&](r::CommandList& cl, Target& into, std::uint64_t offset) {
            const r::TextureBarrier tb{into.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
            cl.barrier({&tb, 1}, {});
            cl.begin_render_pass(pass_into(into.color));
            cl.set_pipeline(p);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, b0, 0);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 1, b1, offset);
            cl.draw(3, 1, 0, 0);
            cl.end_render_pass();
        };
        const std::uint64_t packed_before = r::gles_stats(*dev).record_bytes;
        run(*dev, [&](r::CommandList& cl) {
            cl.copy_buffer(up, 0, b1, 0, sizeof two);
            draw_at(cl, t, 0);
            draw_at(cl, t2, 16);
        });
        const std::uint64_t packed_bytes = r::gles_stats(*dev).record_bytes - packed_before;
        px = t.read();
        const std::vector<std::uint8_t> px2 = t2.read();
        std::printf("    %s: two offsets of one buffer, %llu record bytes written\n", class_name(cls), static_cast<unsigned long long>(packed_bytes));
        JAGE_CHECK(near(px.data(), 255, 0, 200, 255) && near(px2.data(), 255, 70, 0, 255) && packed_bytes == sizeof two);
        // the submit's buffers are packed before its first draw binds the pack: a second buffer a later draw reads is no late write
        const std::uint32_t other[8] = {0, 40, 0, 0, 0, 0, 0, 0};
        bd.size = sizeof other;
        bd.name = "records-other";
        const r::BufferHandle b2 = dev->create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(other), sizeof other));
        const auto draw_buffers = [&](r::CommandList& cl, Target& into, r::BufferHandle slot1) {
            const r::TextureBarrier tb{into.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
            cl.barrier({&tb, 1}, {});
            cl.begin_render_pass(pass_into(into.color));
            cl.set_pipeline(p);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, b0, 0);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 1, slot1, 0);
            cl.draw(3, 1, 0, 0);
            cl.end_render_pass();
        };
        const r::GlesStats late_before = r::gles_stats(*dev);
        run(*dev, [&](r::CommandList& cl) {
            draw_buffers(cl, t, b1);
            draw_buffers(cl, t2, b2);
        });
        const r::GlesStats late_after = r::gles_stats(*dev);
        std::printf("    %s: two buffers in one submit, %llu pack writes, %llu late\n", class_name(cls), static_cast<unsigned long long>(late_after.pack_writes - late_before.pack_writes),
                    static_cast<unsigned long long>(late_after.pack_writes_late - late_before.pack_writes_late));
        JAGE_CHECK(late_after.pack_writes_late == late_before.pack_writes_late && near(t2.read().data(), 255, 40, 0, 255));
        // an unchanged buffer is packed once per ring texture and then found again: six submits, no write after the third
        std::uint64_t writes[6] = {};
        for (int i = 0; i < 6; ++i) {
            const std::uint64_t w0 = r::gles_stats(*dev).pack_writes;
            run(*dev, [&](r::CommandList& cl) { draw_buffers(cl, t2, b2); });
            writes[i] = r::gles_stats(*dev).pack_writes - w0;
        }
        std::printf("    %s: an unchanged buffer over six submits, pack writes %llu %llu %llu %llu %llu %llu\n", class_name(cls), static_cast<unsigned long long>(writes[0]),
                    static_cast<unsigned long long>(writes[1]), static_cast<unsigned long long>(writes[2]), static_cast<unsigned long long>(writes[3]), static_cast<unsigned long long>(writes[4]),
                    static_cast<unsigned long long>(writes[5]));
        JAGE_CHECK(writes[0] + writes[1] + writes[2] <= 3 && writes[3] == 0 && writes[4] == 0 && writes[5] == 0);
        // a buffer changed at both ends rewrites only those ranges in the ring texture's older copy: 32 bytes a submit, not its 4 KiB
        std::vector<std::uint32_t> wide(1024, 0);
        bd.size = wide.size() * 4;
        bd.usage = r::BufferUsage::Storage | r::BufferUsage::CopyDest;
        bd.name = "records-wide";
        const r::BufferHandle b3 = dev->create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(wide.data()), wide.size() * 4));
        std::uint64_t written[6] = {};
        for (int i = 0; i < 6; ++i) {
            const std::uint32_t texel[4] = {0, 0, static_cast<std::uint32_t>(10 * i), 0};
            std::memcpy(dev->map(up), texel, sizeof texel);
            const std::uint64_t r0 = r::gles_stats(*dev).record_bytes;
            run(*dev, [&](r::CommandList& cl) {
                cl.copy_buffer(up, 0, b3, 0, sizeof texel);
                cl.copy_buffer(up, 0, b3, wide.size() * 4 - sizeof texel, sizeof texel);
                draw_buffers(cl, t2, b3);
            });
            written[i] = r::gles_stats(*dev).record_bytes - r0;
        }
        std::printf("    %s: a 4 KiB buffer changed in 16 bytes at each end a submit writes %llu %llu %llu %llu %llu %llu record bytes\n", class_name(cls), static_cast<unsigned long long>(written[0]),
                    static_cast<unsigned long long>(written[1]), static_cast<unsigned long long>(written[2]), static_cast<unsigned long long>(written[3]),
                    static_cast<unsigned long long>(written[4]), static_cast<unsigned long long>(written[5]));
        JAGE_CHECK(written[3] == 32 && written[4] == 32 && written[5] == 32 && near(t2.read().data(), 255, 0, 50, 255));
        // the same buffer read through the pack, beside a larger buffer that takes the draw's own record: changed by a copy in the submit that draws it,
        // the ring texture's older copy is updated in place by those 32 bytes
        std::vector<std::uint32_t> huge(2048, 0);
        std::copy(std::begin(big), std::end(big), huge.begin());
        bd.size = huge.size() * 4;
        bd.usage = r::BufferUsage::Storage;
        bd.name = "records-huge";
        const r::BufferHandle b4 = dev->create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(huge.data()), huge.size() * 4));
        const auto draw_packed = [&](r::CommandList& cl, Target& into, r::BufferHandle slot1) {
            const r::TextureBarrier tb{into.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
            cl.barrier({&tb, 1}, {});
            cl.begin_render_pass(pass_into(into.color));
            cl.set_pipeline(p);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, b4, 0);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 1, slot1, 0);
            cl.draw(3, 1, 0, 0);
            cl.end_render_pass();
        };
        std::uint64_t packed_written[6] = {};
        for (int i = 0; i < 6; ++i) {
            const std::uint32_t texel[4] = {0, 0, static_cast<std::uint32_t>(10 * i + 5), 0};
            std::memcpy(dev->map(up), texel, sizeof texel);
            const std::uint64_t r0 = r::gles_stats(*dev).record_bytes;
            run(*dev, [&](r::CommandList& cl) {
                cl.copy_buffer(up, 0, b3, 0, sizeof texel);
                cl.copy_buffer(up, 0, b3, wide.size() * 4 - sizeof texel, sizeof texel);
                draw_packed(cl, t2, b3);
            });
            packed_written[i] = r::gles_stats(*dev).record_bytes - r0;
        }
        std::printf("    %s: the 4 KiB buffer through the pack, changed in the submit that draws it, writes %llu %llu %llu %llu %llu %llu record bytes\n", class_name(cls),
                    static_cast<unsigned long long>(packed_written[0]), static_cast<unsigned long long>(packed_written[1]), static_cast<unsigned long long>(packed_written[2]),
                    static_cast<unsigned long long>(packed_written[3]), static_cast<unsigned long long>(packed_written[4]), static_cast<unsigned long long>(packed_written[5]));
        JAGE_CHECK(packed_written[3] == 32 && packed_written[4] == 32 && packed_written[5] == 32 && near(t2.read().data(), 255, 0, 55, 255));
        // a submit that does not read the buffer between two that change it keeps the ring texture's older copy: two submits a frame, as a renderer makes them
        std::uint64_t alternating[12] = {};
        for (int i = 0; i < 12; ++i) {
            const std::uint32_t texel[4] = {0, 0, static_cast<std::uint32_t>(10 * i + 7), 0};
            std::memcpy(dev->map(up), texel, sizeof texel);
            const std::uint64_t r0 = r::gles_stats(*dev).record_bytes;
            run(*dev, [&](r::CommandList& cl) {
                if (i % 2 == 0) {
                    cl.copy_buffer(up, 0, b3, 0, sizeof texel);
                    cl.copy_buffer(up, 0, b3, wide.size() * 4 - sizeof texel, sizeof texel);
                    draw_packed(cl, t2, b3);
                } else {
                    draw_packed(cl, t, b2);
                }
            });
            alternating[i] = r::gles_stats(*dev).record_bytes - r0;
        }
        std::printf("    %s: changed every other submit, the other submits reading another buffer, the even submits write", class_name(cls));
        for (int i = 0; i < 12; i += 2) std::printf(" %llu", static_cast<unsigned long long>(alternating[i]));
        std::printf(" record bytes\n");
        JAGE_CHECK(alternating[6] == 32 && alternating[8] == 32 && alternating[10] == 32 && near(t2.read().data(), 255, 0, 107, 255));
        dev->destroy(b4);
        dev->destroy(b3);
        dev->destroy(b2);
        // Upload storage buffers the CPU writes through map: the own record texture (unit 0) and the packed one (unit 1) take the new bytes each submit
        r::BufferDesc ub;
        ub.memory = r::MemoryKind::Upload;
        ub.usage = r::BufferUsage::Storage;
        ub.size = sizeof big;
        ub.name = "records-upload-big";
        const r::BufferHandle ub0 = dev->create_buffer(ub);
        ub.size = sizeof small;
        ub.name = "records-upload-small";
        const r::BufferHandle ub1 = dev->create_buffer(ub);
        for (const std::uint32_t value : {40u, 160u}) {
            auto* m0 = static_cast<std::uint32_t*>(dev->map(ub0));
            auto* m1 = static_cast<std::uint32_t*>(dev->map(ub1));
            JAGE_CHECK(m0 != nullptr && m1 != nullptr);
            if (m0 == nullptr || m1 == nullptr) break;
            std::memset(m0, 0, sizeof big);
            std::memset(m1, 0, sizeof small);
            m0[4] = value;      // texel 1 of slot 0: red
            m1[1] = value + 1;  // texel 0 of slot 1: green
            run(*dev, [&](r::CommandList& cl) { draw_with(cl, ub0, ub1); });
            px = t.read();
            if (!near(px.data(), static_cast<int>(value), static_cast<int>(value + 1), 0, 255)) print_px("records through map", px.data());
            JAGE_CHECK(near(px.data(), static_cast<int>(value), static_cast<int>(value + 1), 0, 255));
        }
        // A draw past the first binding, then a different offset and a partial update of the first.
        const auto reach = dev->capabilities().max_storage_range;
        if (reach <= (512ull << 20)) {
            const auto stride = std::max<std::uint64_t>(256, dev->capabilities().storage_offset_alignment);
            const auto base = (reach + stride - 1) / stride * stride;
            r::BufferDesc window;
            window.size = base + 2 * stride;
            window.usage = r::BufferUsage::Storage | r::BufferUsage::CopyDest;
            window.name = "jage-record-windows";
            const auto large = dev->create_buffer(window);
            JAGE_CHECK(large.valid());
            for (const int red : {21, 97, 173}) {
                const auto at = red == 97 ? base + stride : base;
                const std::uint32_t texel[4] = {static_cast<std::uint32_t>(red), 0, 0, 0};
                std::memcpy(dev->map(up), texel, sizeof texel);
                run(*dev, [&](r::CommandList& cl) {
                    cl.copy_buffer(up, 0, large, at + 16, sizeof texel);
                    draw_with(cl, large, ub1, at);
                });
                JAGE_CHECK(near(t.read().data(), red, 161, 0, 255));
            }
            dev->destroy(large);
        }
        // two packed slots, the second larger than the pack holds: the pack grows before the draw packs either, so both read their own bytes
        constexpr char three_text[] = R"(#version 300 es
precision highp float;
precision highp int;
uniform highp usampler2D gRecords[2];
layout(std140) uniform JageRecordMap { uvec4 slots[12]; } gRecordMap;
layout(location = 0) out highp vec4 o;
uvec4 record(uint slot, uint texel) {
    uvec4 m = gRecordMap.slots[slot];
    uint t = m.y + texel;
    ivec2 c = ivec2(int(t % 2048u), int(t / 2048u));
    return m.x == 0u ? texelFetch(gRecords[0], c, 0) : texelFetch(gRecords[1], c, 0);
}
void main() { o = vec4(record(0u, 0u).x, record(1u, 0u).y, record(2u, 0u).z, 255u) / 255.0; }
)";
        const r::ShaderBinding three_bindings[] = {{"gRecords", r::BindingKind::Texture, g::kTableSet, g::kRecords, 2, false},
                                                   {"JageRecordMap", r::BindingKind::ConstantBuffer, g::kTableSet, g::kRecordMapBlock, g::kRecordMapBytes, false},
                                                   {"gOwn", r::BindingKind::StorageBuffer, g::kParameterSet, 0, 0, false},
                                                   {"gSmall", r::BindingKind::StorageBuffer, g::kParameterSet, 1, 0, false},
                                                   {"gLarge", r::BindingKind::StorageBuffer, g::kParameterSet, 2, 0, false}};
        auto three_fs = shader(*dev, r::ShaderStage::Fragment, three_text, three_bindings, "three-records-fs");
        pd.fragment = three_fs.get();
        const r::PipelineHandle three = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(three.valid());
        const auto storage_with = [&](std::size_t bytes, std::uint32_t component, std::uint32_t value, std::string_view name) {
            std::vector<std::uint32_t> words(bytes / 4, 0);
            words[component] = value;
            r::BufferDesc sb;
            sb.size = bytes;
            sb.usage = r::BufferUsage::Storage;
            sb.name = name;
            return dev->create_buffer(sb, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words.data()), bytes));
        };
        const r::BufferHandle own = storage_with(48000 * 16, 0, 30, "records-own");
        const r::BufferHandle tiny = storage_with(16, 1, 50, "records-tiny");
        const r::BufferHandle large = storage_with(40000 * 16, 2, 70, "records-large");
        run(*dev, [&](r::CommandList& cl) {
            const r::TextureBarrier tb{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
            cl.barrier({&tb, 1}, {});
            cl.begin_render_pass(pass_into(t.color));
            cl.set_pipeline(three);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, own, 0);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 1, tiny, 0);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 2, large, 0);
            cl.draw(3, 1, 0, 0);
            cl.end_render_pass();
        });
        px = t.read();
        if (!near(px.data(), 30, 50, 70, 255)) print_px("three records", px.data());
        JAGE_CHECK(near(px.data(), 30, 50, 70, 255));
        // a buffer without BufferUsage::Storage is refused as a storage slot
        {
            RhiErrors refused;
            run(*dev, [&](r::CommandList& cl) {
                cl.begin_render_pass(pass_into(t.color));
                cl.set_pipeline(three);
                cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, up, 0);
                cl.end_render_pass();
            });
            JAGE_CHECK(refused.has("set_parameter_buffer: a buffer is bound as a storage buffer without BufferUsage::Storage"));
        }
        for (const r::BufferHandle b : {b0, b1, up, ub0, ub1, own, tiny, large}) dev->destroy(b);
        dev->destroy(three);
        dev->destroy(p);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// gl31 runs compute that writes a storage buffer; gl30 refuses compute stages.
JAGE_TEST(gles, compute_on_gl31_only) {
#if defined(JAGE_RHI_GLES)
    constexpr char cs_text[] = R"(#version 310 es
layout(local_size_x = 64) in;
layout(std430, binding = 0) buffer Out { uint v[]; } gOut;
void main() { gOut.v[gl_GlobalInvocationID.x] = gl_GlobalInvocationID.x * 3u + 1u; }
)";
    const r::ShaderBinding cs_bindings[] = {{"Out", r::BindingKind::StorageBuffer, g::kParameterSet, 0, 0, true}};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        r::ShaderDesc sd;
        sd.stage = r::ShaderStage::Compute;
        sd.code = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(cs_text), sizeof cs_text - 1);
        sd.bindings = cs_bindings;
        sd.threadgroup[0] = 64;
        sd.name = "fill-cs";
        auto cs = dev->create_shader(sd);
        if (cls == r::DeviceClass::Gl30) {
            JAGE_CHECK(cs == nullptr && jage::core::diagnostic_counts().error == errors + 1);
            continue;
        }
        JAGE_CHECK(cs != nullptr);
        r::ComputePipelineDesc cd;
        cd.compute = cs.get();
        const r::PipelineHandle p = dev->create_compute_pipeline(cd);
        JAGE_CHECK(p.valid());
        r::BufferDesc bd;
        bd.size = 64 * 4;
        bd.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
        const r::BufferHandle buf = dev->create_buffer(bd);
        bd.memory = r::MemoryKind::Readback;
        bd.usage = r::BufferUsage::CopyDest;
        const r::BufferHandle rb = dev->create_buffer(bd);
        run(*dev, [&](r::CommandList& cl) {
            cl.begin_compute_pass(r::ComputePassDesc{"fill", {}, r::kNoTimestamp, r::kNoTimestamp});
            cl.set_pipeline(p);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, buf, 0);
            cl.dispatch(1, 1, 1);
            cl.end_compute_pass();
            const r::BufferBarrier bb{buf, r::ResourceState::ShaderWrite, r::ResourceState::CopySource};
            cl.barrier({}, {&bb, 1});
            cl.copy_buffer(buf, 0, rb, 0, bd.size);
        });
        const auto* v = static_cast<const std::uint32_t*>(dev->map(rb));
        bool ok = true;
        for (std::uint32_t i = 0; i < 64; ++i) ok = ok && v[i] == i * 3 + 1;
        JAGE_CHECK(ok);
        dev->destroy(buf);
        dev->destroy(rb);
        dev->destroy(p);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A dispatch stores into a mip the barriers left outside the texture's levels: the mip after the one it reads, and mip 0 once it left the read state.
JAGE_TEST(gles, a_dispatch_stores_into_a_mip_outside_the_read_levels) {
#if defined(JAGE_RHI_GLES)
    constexpr char box_text[] = R"(#version 310 es
precision highp float;
layout(local_size_x = 4, local_size_y = 4) in;
uniform highp sampler2D gIn;
layout(binding = 0, rgba8) uniform highp writeonly image2D gOut;
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    imageStore(gOut, p, texelFetch(gIn, p * 2, 0));
}
)";
    constexpr char fill_text[] = R"(#version 310 es
precision highp float;
layout(local_size_x = 8, local_size_y = 8) in;
layout(binding = 0, rgba8) uniform highp writeonly image2D gOut;
void main() { imageStore(gOut, ivec2(gl_GlobalInvocationID.xy), vec4(0.0, 1.0, 0.0, 1.0)); }
)";
    const r::ShaderBinding box_bindings[] = {{"gIn", r::BindingKind::Texture, g::kParameterSet, 0, 1, false}, {"gOut", r::BindingKind::StorageTexture, g::kParameterSet, 0, 0, true}};
    const r::ShaderBinding fill_bindings[] = {{"gOut", r::BindingKind::StorageTexture, g::kParameterSet, 0, 0, true}};
    std::unique_ptr<r::Device> dev = make_device(r::DeviceClass::Gl31);
    if (dev == nullptr) return;
    std::vector<std::unique_ptr<r::ShaderObject>> shaders;
    const auto pipeline = [&](std::string_view text, std::span<const r::ShaderBinding> bindings, std::uint32_t group, std::string_view name) {
        r::ShaderDesc sd;
        sd.stage = r::ShaderStage::Compute;
        sd.code = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
        sd.bindings = bindings;
        sd.threadgroup[0] = sd.threadgroup[1] = group;
        sd.name = name;
        shaders.push_back(dev->create_shader(sd));
        JAGE_CHECK(shaders.back() != nullptr);
        r::ComputePipelineDesc cd;
        cd.compute = shaders.back().get();
        cd.name = name;
        return shaders.back() != nullptr ? dev->create_compute_pipeline(cd) : r::PipelineHandle{};
    };
    const r::PipelineHandle box = pipeline(box_text, box_bindings, 4, "box-cs"), fill = pipeline(fill_text, fill_bindings, 8, "fill-cs");
    JAGE_CHECK(box.valid() && fill.valid());
    if (!box.valid() || !fill.valid()) return;
    Target t(*dev, 8, 8, 2, r::TextureUsage::Sampled | r::TextureUsage::Storage);
    RhiErrors none;
    run(*dev, [&](r::CommandList& cl) {
        const r::TextureBarrier clear{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget, r::TextureRange{0, 1}};
        cl.barrier({&clear, 1}, {});
        r::RenderPassDesc rp = pass_into(t.color, 0, "red");
        rp.colors[0].clear[0] = rp.colors[0].clear[3] = 1.0f;
        cl.begin_render_pass(rp);
        cl.end_render_pass();
        // mip 0 is the only read mip, so the levels hold it alone while the dispatch stores into mip 1
        const r::TextureBarrier before[] = {{t.color, r::ResourceState::RenderTarget, r::ResourceState::ShaderRead, r::TextureRange{0, 1}},
                                            {t.color, r::ResourceState::Undefined, r::ResourceState::ShaderWrite, r::TextureRange{1, 1}}};
        cl.barrier(before, {});
        cl.begin_compute_pass(r::ComputePassDesc{"box", {}, r::kNoTimestamp, r::kNoTimestamp});
        cl.set_pipeline(box);
        cl.set_parameter_texture(r::BindingKind::Texture, 0, t.color, r::TextureRange{0, 1});
        cl.set_parameter_texture(r::BindingKind::StorageTexture, 0, t.color, r::TextureRange{1, 1});
        cl.dispatch(1, 1, 1);
        cl.end_compute_pass();
        const r::TextureBarrier after[] = {{t.color, r::ResourceState::ShaderRead, r::ResourceState::RenderTarget, r::TextureRange{0, 1}},
                                           {t.color, r::ResourceState::ShaderWrite, r::ResourceState::RenderTarget, r::TextureRange{1, 1}}};
        cl.barrier(after, {});
    });
    const std::vector<std::uint8_t> mip1 = t.read(1);
    if (!near(mip1.data(), 255, 0, 0, 255)) print_px("mip 1 after the box dispatch", mip1.data());
    JAGE_CHECK(near(mip1.data(), 255, 0, 0, 255) && near(mip1.data() + 15 * 4, 255, 0, 0, 255));
    run(*dev, [&](r::CommandList& cl) {
        // both mips were read, then mip 0 leaves the read state: the levels keep mip 1 while the dispatch stores into mip 0
        const r::TextureBarrier read[] = {{t.color, r::ResourceState::CopySource, r::ResourceState::ShaderRead, r::TextureRange{1, 1}},
                                          {t.color, r::ResourceState::RenderTarget, r::ResourceState::ShaderRead, r::TextureRange{0, 1}}};
        cl.barrier(read, {});
        const r::TextureBarrier write{t.color, r::ResourceState::ShaderRead, r::ResourceState::ShaderWrite, r::TextureRange{0, 1}};
        cl.barrier({&write, 1}, {});
        cl.begin_compute_pass(r::ComputePassDesc{"fill", {}, r::kNoTimestamp, r::kNoTimestamp});
        cl.set_pipeline(fill);
        cl.set_parameter_texture(r::BindingKind::StorageTexture, 0, t.color, r::TextureRange{0, 1});
        cl.dispatch(1, 1, 1);
        cl.end_compute_pass();
        const r::TextureBarrier after{t.color, r::ResourceState::ShaderWrite, r::ResourceState::RenderTarget, r::TextureRange{0, 1}};
        cl.barrier({&after, 1}, {});
    });
    const std::vector<std::uint8_t> mip0 = t.read(0);
    if (!near(mip0.data(), 0, 255, 0, 255)) print_px("mip 0 after the fill dispatch", mip0.data());
    JAGE_CHECK(near(mip0.data(), 0, 255, 0, 255) && near(mip0.data() + 63 * 4, 0, 255, 0, 255));
    if (!none.text.empty()) std::printf("    %s", none.text.c_str());
    JAGE_CHECK(none.text.empty());
    dev->destroy(box);
    dev->destroy(fill);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// Pass timestamps where EXT_disjoint_timer_query exists.
JAGE_TEST(gles, pass_timestamps) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        if (!dev->capabilities().timestamps) { std::printf("    %s: no EXT_disjoint_timer_query: skipped\n", class_name(cls)); continue; }
        const r::QueryPoolHandle pool = dev->create_query_pool(2);
        Target t(*dev, 4, 4);
        run(*dev, [&](r::CommandList& cl) {
            const r::TextureBarrier tb{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
            cl.barrier({&tb, 1}, {});
            r::RenderPassDesc rp = pass_into(t.color);
            rp.timestamps = pool;
            rp.timestamp_begin = 0;
            rp.timestamp_end = 1;
            cl.begin_render_pass(rp);
            cl.end_render_pass();
        });
        std::uint64_t ns[2] = {};
        JAGE_CHECK(dev->resolve_timestamps(pool, ns));
        JAGE_CHECK(ns[0] != 0 && ns[1] >= ns[0]);
        dev->destroy(pool);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

JAGE_TEST(gles, unwritten_timestamps_read_zero_and_a_disjoint_resolve_is_discarded) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        if (!dev->capabilities().timestamps) { std::printf("    %s: no EXT_disjoint_timer_query: skipped\n", class_name(cls)); continue; }
        const std::uint64_t messages = r::validation_count_in_process().messages;
        const r::QueryPoolHandle pool = dev->create_query_pool(6);
        Target t(*dev, 4, 4);
        std::uint64_t ns[6] = {};
        JAGE_CHECK(dev->resolve_timestamps(pool, ns));
        run(*dev, [&](r::CommandList& cl) {
            const r::TextureBarrier tb{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
            cl.barrier({&tb, 1}, {});
            r::RenderPassDesc rp = pass_into(t.color);
            rp.timestamps = pool;
            rp.timestamp_begin = 2;
            rp.timestamp_end = 3;
            cl.begin_render_pass(rp);
            cl.end_render_pass();
        });
        JAGE_CHECK(dev->resolve_timestamps(pool, ns));
        std::printf("    %s: %llu %llu %llu %llu %llu %llu\n", class_name(cls), static_cast<unsigned long long>(ns[0]), static_cast<unsigned long long>(ns[1]), static_cast<unsigned long long>(ns[2]),
                    static_cast<unsigned long long>(ns[3]), static_cast<unsigned long long>(ns[4]), static_cast<unsigned long long>(ns[5]));
        JAGE_CHECK(ns[0] == 0 && ns[1] == 0 && ns[4] == 0 && ns[5] == 0);
        JAGE_CHECK(ns[2] != 0 && ns[3] >= ns[2]);
        const std::uint64_t disjoint = r::gles_stats(*dev).timestamps_disjoint;
        r::gles_mark_disjoint(*dev);
        JAGE_CHECK(!dev->resolve_timestamps(pool, ns));
        JAGE_CHECK(ns[2] == 0 && ns[3] == 0);
        JAGE_CHECK(r::gles_stats(*dev).timestamps_disjoint == disjoint + 1);
        JAGE_CHECK(dev->resolve_timestamps(pool, ns) && ns[2] != 0);
        dev->destroy(pool);
        const std::uint64_t errors = r::validation_count_in_process().messages - messages;
        std::printf("    %s: GL messages %llu\n", class_name(cls), static_cast<unsigned long long>(errors));
        JAGE_CHECK(errors == 0);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

#if defined(JAGE_RHI_GLES)
namespace {

unsigned long long ull(std::uint64_t v) { return static_cast<unsigned long long>(v); }

// Records with `fn` into one graphics list, submits it, waits and returns the submission's binding counts.
template <typename Fn>
g::BindingCounts counted(r::Device& dev, Fn&& fn) {
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "gles-counted");
    cl->begin();
    fn(*cl);
    cl->end();
    r::CommandList* lists[] = {cl};
    const std::uint64_t fence = dev.submit(r::QueueType::Graphics, lists);
    dev.wait(r::QueueType::Graphics, fence);
    dev.destroy_command_list(cl);
    g::BindingCounts c;
    JAGE_CHECK(g::binding_counts(dev, fence, c));
    return c;
}
void print_counts(r::DeviceClass cls, const char* what, const g::BindingCounts& c) {
    std::printf("    %s %s: %llu unit binds, %llu sampler binds, %llu slot map writes, %llu record map writes, %llu program binds, %llu draws\n", class_name(cls), what,
                ull(c.unit_binds), ull(c.sampler_binds), ull(c.slot_map_writes), ull(c.record_map_writes), ull(c.program_binds), ull(c.draws));
}
// Frames enough for the device to release what was destroyed.
void settle(r::Device& dev) {
    for (int i = 0; i < 4; ++i) { dev.begin_frame(); dev.end_frame(); }
}
void readable(r::CommandList& cl, std::initializer_list<r::TextureHandle> textures) {
    std::vector<r::TextureBarrier> tb;
    for (const r::TextureHandle h : textures) tb.push_back(r::TextureBarrier{h, r::ResourceState::CopyDest, r::ResourceState::ShaderRead});
    cl.barrier(tb, {});
}
void open_pass(r::CommandList& cl, Target& t) {
    const r::TextureBarrier tb{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
    cl.barrier({&tb, 1}, {});
    cl.begin_render_pass(pass_into(t.color));
}
void close_pass(r::CommandList& cl, Target& t) {
    cl.end_render_pass();
    const r::TextureBarrier back{t.color, r::ResourceState::RenderTarget, r::ResourceState::RenderTarget};
    cl.barrier({&back, 1}, {});
}
void push(r::CommandList& cl, std::initializer_list<std::uint32_t> handles) {
    std::uint32_t h[8] = {};
    std::uint32_t n = 0;
    for (const std::uint32_t v : handles) h[n++] = v;
    cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(h), sizeof h));
}
// One pass into `t`: `pipeline`, the list's window `window`, the push `handles`, `uses` declared before it.
void slots_pass(r::CommandList& cl, Target& t, r::PipelineHandle pipeline, std::uint32_t window, std::initializer_list<std::uint32_t> handles, std::span<const r::TextureHandle> uses) {
    cl.use_resources(uses, {});
    open_pass(cl, t);
    cl.set_pipeline(pipeline);
    cl.set_bindless_window(window, 0);
    push(cl, handles);
    cl.draw(3, 1, 0, 0);
    close_pass(cl, t);
}

}  // namespace
#endif

// A draw whose program, window, pass reads and maps match the draw before it makes no binding call and writes no map.
JAGE_TEST(gles, a_repeated_draw_makes_no_binding_call) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 5, 1);
        const r::TextureHandle uses[] = {s.a, s.cube, s.b};
        const g::BindingCounts first = counted(*dev, [&](r::CommandList& cl) { s.draw(cl, t, uses); });
        const g::BindingCounts one = counted(*dev, [&](r::CommandList& cl) { s.draw(cl, t, uses); });
        const g::BindingCounts two = counted(*dev, [&](r::CommandList& cl) { s.draw(cl, t, uses, {}, 2); });
        print_counts(cls, "first draw", first);
        print_counts(cls, "one draw", one);
        print_counts(cls, "two draws", two);
        JAGE_CHECK(first.unit_binds >= 4 && first.slot_map_writes == 1 && first.program_binds == 1);
        JAGE_CHECK(one.draws == 1 && two.draws == 2 && one.unit_binds == 0 && one.sampler_binds == 0 && one.program_binds == 0 && one.slot_map_writes == 1);
        JAGE_CHECK(two.unit_binds == 0 && two.sampler_binds == 0 && two.program_binds == 0 && two.slot_map_writes == 1 && two.record_map_writes == one.record_map_writes);
        const std::vector<std::uint8_t> px = t.read();
        JAGE_CHECK(near(px.data() + 4, 0, 255, 0, 255) && near(px.data() + 8, 0, 0, 255, 255) && near(px.data() + 12, 255, 255, 0, 255));
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A slot unit the draw's placement leaves out holds no texture and no sampler, whatever an earlier draw bound there.
JAGE_TEST(gles, a_unit_the_placement_leaves_out_holds_nothing) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 5, 1);
        const r::TextureHandle wide[] = {s.a, s.cube, s.b}, narrow[] = {s.a};
        run(*dev, [&](r::CommandList& cl) { s.draw(cl, t, wide); });
        r::GlesUnit u[16];
        JAGE_CHECK(r::gles_bound_units(*dev, u, 16) == 11 && u[2].texture == r::gles_texture_name(*dev, s.material) && u[10].texture == r::gles_texture_name(*dev, s.cube));
        const auto units = [&] {
            std::string line;
            for (std::uint32_t i = 0; i < 11; ++i) line += " " + std::to_string(u[i].texture) + "/" + std::to_string(u[i].sampler);
            return line;
        };
        // a alone: a in 2D slot 0, the window's material in slot 1; slot 2 and the cube slot are left out
        const g::BindingCounts first = counted(*dev, [&](r::CommandList& cl) { s.draw(cl, t, narrow); });
        JAGE_CHECK(r::gles_bound_units(*dev, u, 16) == 11);
        std::printf("    %s: units after the narrow draw, texture/sampler:%s\n", class_name(cls), units().c_str());
        JAGE_CHECK(u[0].texture == r::gles_texture_name(*dev, s.a) && u[1].texture == r::gles_texture_name(*dev, s.material));
        for (std::uint32_t i = 2; i < 11; ++i) JAGE_CHECK(u[i].texture == 0 && u[i].sampler == 0);
        // a draw that follows a fresh device's first draws the same units: the same placement gives the same units whatever came before
        std::unique_ptr<r::Device> fresh_dev = make_device(cls);
        if (fresh_dev != nullptr) {
            SlotsScene fs(*fresh_dev);
            Target ft(*fresh_dev, 5, 1);
            const r::TextureHandle fresh_narrow[] = {fs.a};
            run(*fresh_dev, [&](r::CommandList& cl) { fs.draw(cl, ft, fresh_narrow); });
            r::GlesUnit f[16];
            JAGE_CHECK(r::gles_bound_units(*fresh_dev, f, 16) == 11);
            for (std::uint32_t i = 0; i < 11; ++i) JAGE_CHECK((f[i].texture == 0) == (u[i].texture == 0) && (f[i].sampler == 0) == (u[i].sampler == 0));
        }
        const g::BindingCounts again = counted(*dev, [&](r::CommandList& cl) { s.draw(cl, t, narrow); });
        print_counts(cls, "the narrow draw after the wide one", first);
        print_counts(cls, "the narrow draw again", again);
        // the material moves to slot 1, slot 2 and the cube slot are cleared: three texture binds, and the two cleared units give up their samplers
        JAGE_CHECK(first.unit_binds == 3 && first.sampler_binds == 2);
        JAGE_CHECK(again.unit_binds == 0 && again.sampler_binds == 0);
        const std::vector<std::uint8_t> px = t.read();
        JAGE_CHECK(near(px.data(), 128, 128, 128, 255, 2) && near(px.data() + 4, 255, 255, 255, 255) && near(px.data() + 8, 255, 255, 255, 255) && near(px.data() + 12, 255, 255, 0, 255));
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

#if defined(JAGE_RHI_GLES)
// One draw of the slots program in `window`, its first pixel sampled at `index`.
void sample_at(r::CommandList& cl, SlotsScene& s, Target& t, std::uint32_t window, std::uint32_t index, std::initializer_list<r::TextureHandle> made, std::span<const r::TextureHandle> uses = {}) {
    if (made.size() > 0) readable(cl, made);
    if (!uses.empty()) cl.use_resources(uses, {});
    open_pass(cl, t);
    cl.set_pipeline(s.pipeline);
    cl.set_bindless_window(window, 0);
    push(cl, {index});
    cl.draw(3, 1, 0, 0);
    close_pass(cl, t);
}
constexpr std::uint8_t kBlackWhite[] = {0, 0, 0, 255, 255, 255, 255, 255};
r::SamplerHandle nearest_sampler(r::Device& dev) {
    r::SamplerDesc nd;
    nd.min = nd.mag = nd.mip = r::Filter::Nearest;
    nd.u = nd.v = nd.w = r::AddressMode::ClampToEdge;
    return dev.create_sampler(nd);
}
// the middle of a black and white pair: white under the nearest sampler, grey under the device's linear one
bool reads_nearest(Target& t) { const std::vector<std::uint8_t> px = t.read(); return near(px.data(), 255, 255, 255, 255); }
bool reads_linear(Target& t) { const std::vector<std::uint8_t> px = t.read(); return near(px.data(), 128, 128, 128, 255, 2); }
#endif

// A texture replaced under its index (rebind_bindless) keeps the sampler set for the index that reads it, also through two replacements with no draw between.
JAGE_TEST(gles, a_rebound_index_keeps_its_table_sampler) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 1, 1);
        const r::SamplerHandle nearest = nearest_sampler(*dev);
        const std::uint32_t held = dev->bindless_index(s.material);
        const r::TextureHandle next = texture_with(*dev, r::TextureType::Texture2D, 2, 1, kBlackWhite, r::BindlessResidency::Window, "material-next");
        JAGE_CHECK(dev->rebind_bindless(held, next));
        run(*dev, [&](r::CommandList& cl) { sample_at(cl, s, t, 0, s.material_at, {next}); });
        JAGE_CHECK(reads_linear(t));
        dev->set_table_sampler(s.material_at, nearest);
        run(*dev, [&](r::CommandList& cl) { sample_at(cl, s, t, 0, s.material_at, {}); });
        r::GlesUnit u[16];
        JAGE_CHECK(reads_nearest(t) && r::gles_bound_units(*dev, u, 16) == 11 && u[0].texture == r::gles_texture_name(*dev, next) && u[0].sampler == r::gles_sampler_name(*dev, nearest));
        const r::TextureHandle third = texture_with(*dev, r::TextureType::Texture2D, 2, 1, kBlackWhite, r::BindlessResidency::Window, "material-third");
        JAGE_CHECK(dev->rebind_bindless(held, third));
        run(*dev, [&](r::CommandList& cl) { sample_at(cl, s, t, 0, s.material_at, {third}); });
        JAGE_CHECK(r::gles_bound_units(*dev, u, 16) == 11);
        std::printf("    %s: after the rebind unit 0 holds texture %u (the new one %u) under sampler %u (the set one %u)\n", class_name(cls), u[0].texture, r::gles_texture_name(*dev, third), u[0].sampler,
                    r::gles_sampler_name(*dev, nearest));
        JAGE_CHECK(reads_nearest(t) && u[0].texture == r::gles_texture_name(*dev, third) && u[0].sampler == r::gles_sampler_name(*dev, nearest));
        const r::TextureHandle fourth = texture_with(*dev, r::TextureType::Texture2D, 2, 1, kBlackWhite, r::BindlessResidency::Window, "material-fourth");
        const r::TextureHandle fifth = texture_with(*dev, r::TextureType::Texture2D, 2, 1, kBlackWhite, r::BindlessResidency::Window, "material-fifth");
        JAGE_CHECK(dev->rebind_bindless(held, fourth) && dev->rebind_bindless(held, fifth));
        run(*dev, [&](r::CommandList& cl) { sample_at(cl, s, t, 0, s.material_at, {fifth}); });
        JAGE_CHECK(reads_nearest(t) && r::gles_bound_units(*dev, u, 16) == 11 && u[0].texture == r::gles_texture_name(*dev, fifth) && u[0].sampler == r::gles_sampler_name(*dev, nearest));
        // the sampler taken back leaves the unit with the device's own
        dev->set_table_sampler(s.material_at, {});
        run(*dev, [&](r::CommandList& cl) { sample_at(cl, s, t, 0, s.material_at, {}); });
        JAGE_CHECK(reads_linear(t));
        dev->destroy(nearest);
        for (r::TextureHandle h : {next, third, fourth, fifth}) dev->destroy(h);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A draw that waits on jage-gl while the caller replaces its texture reads the table as the replacement left it, under the index's sampler.
JAGE_TEST(gles, a_draw_queued_before_a_rebind_samples_under_the_indexs_sampler) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 1, 1), other(*dev, 1, 1);
        const r::SamplerHandle nearest = nearest_sampler(*dev);
        const std::uint32_t held = dev->bindless_index(s.material);
        const r::TextureHandle first = texture_with(*dev, r::TextureType::Texture2D, 2, 1, kBlackWhite, r::BindlessResidency::Window, "queued-first");
        const r::TextureHandle second = texture_with(*dev, r::TextureType::Texture2D, 2, 1, kBlackWhite, r::BindlessResidency::Window, "queued-second");
        JAGE_CHECK(dev->rebind_bindless(held, first));
        dev->set_table_sampler(s.material_at, nearest);
        run(*dev, [&](r::CommandList& cl) { sample_at(cl, s, t, 0, s.material_at, {first, second}); });
        JAGE_CHECK(reads_nearest(t));
        // a list of many draws ahead keeps jage-gl busy; the list behind it is replayed after the caller's rebind
        r::CommandList* busy = dev->create_command_list(r::QueueType::Graphics, "queued-busy");
        busy->begin();
        open_pass(*busy, other);
        busy->set_pipeline(s.pipeline);
        busy->set_bindless_window(0, 0);
        push(*busy, {s.material_at});
        for (int i = 0; i < 4096; ++i) busy->draw(3, 1, 0, 0);
        close_pass(*busy, other);
        busy->end();
        r::CommandList* behind = dev->create_command_list(r::QueueType::Graphics, "queued-behind");
        behind->begin();
        sample_at(*behind, s, t, 0, s.material_at, {});
        behind->end();
        r::CommandList* one[] = {busy};
        r::CommandList* two[] = {behind};
        (void)dev->submit(r::QueueType::Graphics, one);
        const std::uint64_t fence = dev->submit(r::QueueType::Graphics, two);
        JAGE_CHECK(dev->rebind_bindless(held, second));
        dev->wait(r::QueueType::Graphics, fence);
        r::GlesUnit u[16];
        JAGE_CHECK(r::gles_bound_units(*dev, u, 16) == 11);
        std::printf("    %s: the queued draw met the %s texture under sampler %u (the set one %u)\n", class_name(cls), u[0].texture == r::gles_texture_name(*dev, second) ? "new" : "old", u[0].sampler,
                    r::gles_sampler_name(*dev, nearest));
        JAGE_CHECK(reads_nearest(t) && u[0].sampler == r::gles_sampler_name(*dev, nearest));
        dev->destroy_command_list(busy);
        dev->destroy_command_list(behind);
        dev->set_table_sampler(s.material_at, {});
        dev->destroy(nearest);
        for (r::TextureHandle h : {first, second}) dev->destroy(h);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A replacement through an alias leaves the primary with the old texture; the primary replaced next keeps the sampler set for it.
JAGE_TEST(gles, a_rebind_through_an_alias_then_the_primary_keeps_the_primarys_sampler) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 1, 1);
        const r::SamplerHandle nearest = nearest_sampler(*dev);
        const std::uint32_t primary = dev->bindless_index(s.a), alias = dev->bindless_alias(primary, 1);
        JAGE_CHECK(alias != r::kInvalidBindless);
        dev->set_table_sampler(primary, nearest);
        const std::uint8_t green[] = {0, 255, 0, 255};
        const r::TextureHandle by_alias = texture_with(*dev, r::TextureType::Texture2D, 1, 1, green, r::BindlessResidency::Global, "alias-next");
        const r::TextureHandle by_primary = texture_with(*dev, r::TextureType::Texture2D, 2, 1, kBlackWhite, r::BindlessResidency::Global, "primary-next");
        JAGE_CHECK(dev->rebind_bindless(alias, by_alias) && dev->rebind_bindless(primary, by_primary));
        const r::TextureHandle uses[] = {by_primary};
        run(*dev, [&](r::CommandList& cl) { sample_at(cl, s, t, 0, primary, {by_alias, by_primary}, uses); });
        JAGE_CHECK(reads_nearest(t));
        dev->set_table_sampler(primary, {});
        dev->destroy(nearest);
        for (r::TextureHandle h : {by_alias, by_primary}) dev->destroy(h);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A sampler set for an alias that was given back does not reach the texture that takes the alias next, whatever is replaced in between.
JAGE_TEST(gles, a_sampler_of_a_freed_alias_does_not_reach_the_aliass_next_texture) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 1, 1);
        const r::SamplerHandle nearest = nearest_sampler(*dev);
        const r::TextureHandle old_one = texture_with(*dev, r::TextureType::Texture2D, 2, 1, kBlackWhite, r::BindlessResidency::Window, "freed-old");
        const r::TextureHandle new_one = texture_with(*dev, r::TextureType::Texture2D, 2, 1, kBlackWhite, r::BindlessResidency::Window, "freed-new");
        const std::uint32_t alias = dev->bindless_alias(dev->bindless_index(old_one), 2);
        dev->set_table_sampler(alias, nearest);
        run(*dev, [&](r::CommandList& cl) { sample_at(cl, s, t, 2, alias, {old_one, new_one}); });
        JAGE_CHECK(reads_nearest(t));
        dev->bindless_unalias(alias);
        settle(*dev);
        const std::uint32_t again = dev->bindless_alias(dev->bindless_index(new_one), 2);
        JAGE_CHECK(again == alias);
        JAGE_CHECK(dev->rebind_bindless(dev->bindless_index(old_one), new_one));
        run(*dev, [&](r::CommandList& cl) { sample_at(cl, s, t, 2, again, {}); });
        JAGE_CHECK(reads_linear(t));
        dev->destroy(nearest);
        for (r::TextureHandle h : {old_one, new_one}) dev->destroy(h);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// Two windows that share one of three textures: the switch binds the two units whose texture differs and writes one slot map.
JAGE_TEST(gles, a_window_switch_binds_only_the_entries_that_differ) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        const std::uint8_t red[] = {255, 0, 0, 255}, green[] = {0, 255, 0, 255}, blue[] = {0, 0, 255, 255};
        const r::TextureHandle t1 = texture_with(*dev, r::TextureType::Texture2D, 1, 1, red, r::BindlessResidency::Window, "shared-1");
        const r::TextureHandle t2 = texture_with(*dev, r::TextureType::Texture2D, 1, 1, green, r::BindlessResidency::Window, "shared-2");
        const r::TextureHandle t3 = texture_with(*dev, r::TextureType::Texture2D, 1, 1, blue, r::BindlessResidency::Window, "shared-3");
        const std::uint32_t a1 = dev->bindless_alias(dev->bindless_index(t1), 1), a2 = dev->bindless_alias(dev->bindless_index(t2), 1);
        const std::uint32_t b2 = dev->bindless_alias(dev->bindless_index(t2), 2), b3 = dev->bindless_alias(dev->bindless_index(t3), 2);
        JAGE_CHECK(a1 == g::kGlobalHandles + 16 && a2 == a1 + 1 && b2 == g::kGlobalHandles + 32 && b3 == b2 + 1);
        Target t(*dev, 2, 1);
        const auto two_draws = [&](std::uint32_t second) {
            return counted(*dev, [&](r::CommandList& cl) {
                readable(cl, {t1, t2, t3});
                open_pass(cl, t);
                cl.set_pipeline(s.pipeline);
                cl.set_bindless_window(1, 0);
                push(cl, {a1, a2});
                cl.draw(3, 1, 0, 0);
                cl.set_bindless_window(second, 0);
                if (second == 1) push(cl, {a1, a2});
                else push(cl, {b2, b3});
                cl.draw(3, 1, 0, 0);
                close_pass(cl, t);
            });
        };
        (void)two_draws(1);
        const g::BindingCounts same = two_draws(1);
        const g::BindingCounts switched = two_draws(2);
        print_counts(cls, "one window", same);
        print_counts(cls, "a window switch", switched);
        JAGE_CHECK(same.unit_binds == 0 && same.slot_map_writes == 1);
        // both windows give their two entries ordinals 1 and 2: the slot map the switch needs is the one the stream holds
        JAGE_CHECK(switched.unit_binds == 2 && switched.sampler_binds == 0 && switched.slot_map_writes <= 2 && switched.program_binds == 0);
        const std::vector<std::uint8_t> px = t.read();
        JAGE_CHECK(near(px.data(), 0, 255, 0, 255) && near(px.data() + 4, 0, 0, 255, 255));
        for (const r::TextureHandle h : {t1, t2, t3}) dev->destroy(h);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A cube sampled on unit 0, then a 2D texture on unit 0: a pass into the cube rebinds unit 0's cube target to white and leaves its 2D target.
JAGE_TEST(gles, an_attachment_on_a_draw_unit_is_unbound_at_the_pass_start) {
#if defined(JAGE_RHI_GLES)
    constexpr char cube_fs[] = R"(#version 300 es
precision highp float;
precision highp int;
layout(std140) uniform JageSlotMap { uvec4 entries[68]; } gSlotMap;
layout(std140) uniform JagePush { uvec4 h0; uvec4 h1; } gPush;
uniform highp samplerCube gSlotsCube[1];
layout(location = 0) out highp vec4 o;
void main() {
    uint e = gPush.h0.x;
    uint v = e < 256u ? gSlotMap.entries[e >> 2u][e & 3u] : 0u;
    o = v == 0u ? vec4(1.0) : texture(gSlotsCube[0], vec3(1.0, 0.0, 0.0));
}
)";
    const r::ShaderBinding cube_bindings[] = {kSlotsBindings[0], kSlotsBindings[1], kSlotsBindings[3]};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        auto fs = shader(*dev, r::ShaderStage::Fragment, cube_fs, cube_bindings, "cube-only-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = s.vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.name = "cube-only";
        const r::PipelineHandle cube_only = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(cube_only.valid());
        r::TextureDesc cd;
        cd.type = r::TextureType::TextureCube;
        cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        cd.residency = r::BindlessResidency::Global;
        cd.name = "attached-cube";
        const r::TextureHandle cube = dev->create_texture(cd);
        const auto fill_face = [&](r::CommandList& cl, float red, float blue, r::ResourceState from) {
            const r::TextureBarrier to_target{cube, from, r::ResourceState::RenderTarget};
            cl.barrier({&to_target, 1}, {});
            r::RenderPassDesc rp = pass_into(cube, 0, "into-cube");
            rp.colors[0].layer = 0;
            rp.colors[0].clear[0] = red;
            rp.colors[0].clear[2] = blue;
            rp.colors[0].clear[3] = 1.0f;
            cl.begin_render_pass(rp);
            cl.end_render_pass();
            const r::TextureBarrier to_read{cube, r::ResourceState::RenderTarget, r::ResourceState::ShaderRead};
            cl.barrier({&to_read, 1}, {});
        };
        Target t(*dev, 1, 1);
        const std::uint32_t ci = dev->bindless_index(cube), bi = dev->bindless_index(s.b);
        const r::TextureHandle cube_use[] = {cube}, b_use[] = {s.b};
        run(*dev, [&](r::CommandList& cl) {
            fill_face(cl, 0.0f, 1.0f, r::ResourceState::Undefined);
            slots_pass(cl, t, cube_only, 0, {ci}, cube_use);
        });
        const std::uint32_t cube_name = r::gles_texture_name(*dev, cube), b_name = r::gles_texture_name(*dev, s.b);
        JAGE_CHECK(near(t.read().data(), 0, 0, 255, 255));
        run(*dev, [&](r::CommandList& cl) {
            readable(cl, {s.b});
            slots_pass(cl, t, s.pipeline, 0, {bi}, b_use);
        });
        JAGE_CHECK(r::gles_unit_texture(*dev, 0, g::kSlotsCube) == cube_name && r::gles_unit_texture(*dev, 0, g::kSlots2D) == b_name);
        run(*dev, [&](r::CommandList& cl) { fill_face(cl, 1.0f, 0.0f, r::ResourceState::ShaderRead); });
        JAGE_CHECK(r::gles_unit_texture(*dev, 0, g::kSlotsCube) != cube_name && r::gles_unit_texture(*dev, 0, g::kSlots2D) == b_name);
        run(*dev, [&](r::CommandList& cl) { slots_pass(cl, t, cube_only, 0, {ci}, cube_use); });
        JAGE_CHECK(near(t.read().data(), 255, 0, 0, 255));
        dev->destroy(cube);
        dev->destroy(cube_only);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A destroyed texture leaves no unit of the shadow, so a new texture under the same GL name is bound again.
JAGE_TEST(gles, a_deleted_texture_leaves_no_unit_in_the_shadow) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 1, 1);
        const std::uint8_t yellow[] = {255, 255, 0, 255}, magenta[] = {255, 0, 255, 255};
        const r::TextureHandle first = texture_with(*dev, r::TextureType::Texture2D, 1, 1, yellow, r::BindlessResidency::Global, "deleted-first");
        const r::TextureHandle first_use[] = {first};
        run(*dev, [&](r::CommandList& cl) {
            readable(cl, {first});
            slots_pass(cl, t, s.pipeline, 0, {dev->bindless_index(first)}, first_use);
        });
        const std::uint32_t first_name = r::gles_texture_name(*dev, first);
        JAGE_CHECK(near(t.read().data(), 255, 255, 0, 255) && r::gles_unit_texture(*dev, 0, g::kSlots2D) == first_name);
        dev->destroy(first);
        settle(*dev);
        JAGE_CHECK(r::gles_unit_texture(*dev, 0, g::kSlots2D) != first_name);
        const r::TextureHandle second = texture_with(*dev, r::TextureType::Texture2D, 1, 1, magenta, r::BindlessResidency::Global, "deleted-second");
        std::printf("    %s: the second texture %s the first one's GL name\n", class_name(cls), r::gles_texture_name(*dev, second) == first_name ? "takes" : "does not take");
        const r::TextureHandle second_use[] = {second};
        run(*dev, [&](r::CommandList& cl) {
            readable(cl, {second});
            slots_pass(cl, t, s.pipeline, 0, {dev->bindless_index(second)}, second_use);
        });
        JAGE_CHECK(near(t.read().data(), 255, 0, 255, 255));
        dev->destroy(second);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A destroyed sampler leaves no unit of the shadow, so a new sampler under the same GL name is bound again.
JAGE_TEST(gles, a_deleted_sampler_leaves_no_unit_in_the_shadow) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 1, 1);
        r::SamplerDesc nd;
        nd.min = nd.mag = nd.mip = r::Filter::Nearest;
        nd.u = nd.v = nd.w = r::AddressMode::ClampToEdge;
        const std::uint32_t ai = dev->bindless_index(s.a);
        const r::TextureHandle a_use[] = {s.a};
        const auto draw_a = [&] {
            run(*dev, [&](r::CommandList& cl) {
                readable(cl, {s.a});
                slots_pass(cl, t, s.pipeline, 0, {ai}, a_use);
            });
            return t.read();
        };
        const r::SamplerHandle first = dev->create_sampler(nd);
        dev->set_table_sampler(ai, first);
        JAGE_CHECK(near(draw_a().data(), 255, 255, 255, 255));
        const std::uint32_t first_name = r::gles_sampler_name(*dev, first);
        r::GlesUnit u[16];
        JAGE_CHECK(r::gles_bound_units(*dev, u, 16) == 11 && u[0].sampler == first_name);
        dev->set_table_sampler(ai, {});
        dev->destroy(first);
        settle(*dev);
        JAGE_CHECK(r::gles_bound_units(*dev, u, 16) == 11 && u[0].sampler != first_name);
        const r::SamplerHandle second = dev->create_sampler(nd);
        std::printf("    %s: the second sampler %s the first one's GL name\n", class_name(cls), r::gles_sampler_name(*dev, second) == first_name ? "takes" : "does not take");
        dev->set_table_sampler(ai, second);
        JAGE_CHECK(near(draw_a().data(), 255, 255, 255, 255));
        dev->set_table_sampler(ai, {});
        dev->destroy(second);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A program whose stages declare record buffers and whose text reads none (the sky) is accepted and writes no record map.
JAGE_TEST(gles, a_program_that_declares_record_buffers_and_reads_none_is_accepted) {
#if defined(JAGE_RHI_GLES)
    constexpr char plain_text[] = R"(#version 300 es
precision highp float;
layout(location = 0) out highp vec4 o;
void main() { o = vec4(20.0, 120.0, 220.0, 255.0) / 255.0; }
)";
    constexpr char map_text[] = R"(#version 300 es
precision highp float;
precision highp int;
layout(std140) uniform JageRecordMap { uvec4 slots[12]; } gRecordMap;
layout(location = 0) out highp vec4 o;
void main() { o = vec4(gRecordMap.slots[0].xyz, 255u) / 255.0; }
)";
    const r::ShaderBinding declared[] = {{"gRecords", r::BindingKind::Texture, g::kTableSet, g::kRecords, 2, false},
                                         {"JageRecordMap", r::BindingKind::ConstantBuffer, g::kTableSet, g::kRecordMapBlock, g::kRecordMapBytes, false},
                                         {"gInstances", r::BindingKind::StorageBuffer, g::kParameterSet, 0, 0, false},
                                         {"gLights", r::BindingKind::StorageBuffer, g::kParameterSet, 2, 0, false}};
    const r::ShaderBinding map_only[] = {{"JageRecordMap", r::BindingKind::ConstantBuffer, g::kTableSet, g::kRecordMapBlock, g::kRecordMapBytes, false},
                                         {"gInstances", r::BindingKind::StorageBuffer, g::kParameterSet, 0, 0, false}};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, declared, "declares-records-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, plain_text, declared, "declares-records-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.name = "declares-records";
        r::PipelineHandle p;
        {
            RhiErrors errors;
            p = dev->create_graphics_pipeline(pd);
            if (!errors.text.empty()) std::printf("    %s: %s", class_name(cls), errors.text.c_str());
            JAGE_CHECK(p.valid() && errors.text.empty());
        }
        Target t(*dev, 2, 2);
        const std::uint32_t words[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        r::BufferDesc bd;
        bd.size = sizeof words;
        bd.usage = r::BufferUsage::Storage;
        bd.name = "records-unread";
        const r::BufferHandle unread = dev->create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words), sizeof words));
        const std::uint64_t record_bytes = r::gles_stats(*dev).record_bytes;
        // with and without a buffer at a declared slot: the draw binds no record texture and writes no record map
        for (const bool bound : {false, true}) {
            RhiErrors errors;
            const g::BindingCounts c = counted(*dev, [&](r::CommandList& cl) {
                const r::TextureBarrier tb{t.color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
                cl.barrier({&tb, 1}, {});
                cl.begin_render_pass(pass_into(t.color));
                cl.set_pipeline(p);
                if (bound) cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, unread, 0);
                cl.draw(3, 1, 0, 0);
                cl.end_render_pass();
            });
            const std::vector<std::uint8_t> px = t.read();
            if (!near(px.data(), 20, 120, 220, 255)) print_px("declared records", px.data());
            JAGE_CHECK(near(px.data(), 20, 120, 220, 255));
            JAGE_CHECK(c.draws == 1 && c.record_map_writes == 0 && errors.text.empty());
        }
        JAGE_CHECK(r::gles_stats(*dev).record_bytes == record_bytes);
        // a text that reads the record map without the record textures in its reflection stays refused
        {
            auto plain_vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
            auto map_fs = shader(*dev, r::ShaderStage::Fragment, map_text, map_only, "record-map-only-fs");
            pd.vertex = plain_vs.get();
            pd.fragment = map_fs.get();
            pd.name = "record-map-only";
            RhiErrors errors;
            const r::PipelineHandle refused = dev->create_graphics_pipeline(pd);
            JAGE_CHECK(!refused.valid() && errors.has("reads a storage buffer without the record textures"));
        }
        dev->destroy(unread);
        dev->destroy(p);
    }
#endif
}

// record_at of rhi/records.slang reads all 28 words of a 448-byte record (Material's size) whose texels cross from one row of
// a record texture into the next, from the own record texture and from the pack, as the CPU wrote them.
JAGE_TEST(gles, a_record_reads_its_words_from_the_own_and_the_packed_texture_across_a_row) {
#if defined(JAGE_RHI_GLES)
    constexpr std::uint32_t kWords = 28, kRecords = 80, kCrossing = 73;  // record 73 holds texels 2044 to 2071
    static_assert(kCrossing * kWords < 2048 && (kCrossing + 1) * kWords > 2048 && kCrossing < kRecords);
    std::vector<std::uint32_t> words(std::size_t{kRecords} * kWords * 4);
    std::uint32_t state = 0x2545F491u;
    for (std::uint32_t& w : words) { state = state * 1664525u + 1013904223u; w = state; }
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        const jage::test::TempDir tmp("gles-record-across-a-row");
        const std::string source = jage::platform::join(tmp.path(), "record_row.slang");
        JAGE_CHECK(jage::platform::write_text(source, "import records;\nstruct Rec { uint4 words[28]; };\n"
                                                      "[vk::binding(0, 2)] StructuredBuffer<Rec> gRecsA;\n[vk::binding(1, 2)] StructuredBuffer<Rec> gRecsB;\n"
                                                      "struct Push { uint index; uint slot; uint pad0; uint pad1; };\nConstantBuffer<Push> gPush;\n[shader(\"fragment\")]\n"
                                                      "uint4 fsRecordRow(float4 position : SV_Position) : SV_Target {\n#if JAGE_RECORD_TEXTURES\n"
                                                      "    const Rec got = record_at<Rec, 28>(gPush.slot, gPush.index);\n#else\n"
                                                      "    const Rec got = gPush.slot == 0u ? gRecsA[gPush.index] : gRecsB[gPush.index];\n#endif\n"
                                                      "    const uint x = uint(position.x), c = uint(position.y);\n"
                                                      "    return uint4(got.words[x][c], x, c, 1u);\n}\n"));
        std::vector<r::ShaderBinding> bindings;
        auto fs = r::testing::flat_shader(*dev, jage::shaders::Target::GlslEs, "fsRecordRow", r::ShaderStage::Fragment, bindings, nullptr, source);
        JAGE_CHECK(fs != nullptr);
        if (fs == nullptr) return;
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_formats[0] = r::Format::RGBA32Uint;
        pd.name = "record-across-a-row";
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        r::BufferDesc bd;
        bd.size = words.size() * 4;
        bd.usage = r::BufferUsage::Storage;
        bd.name = "records-across-a-row";
        const r::BufferHandle data = dev->create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words.data()), bd.size));
        const std::vector<std::uint8_t> zeros(std::size_t{4} << 16, 0);
        bd.size = zeros.size();
        bd.name = "records-larger";
        const r::BufferHandle larger = dev->create_buffer(bd, zeros);
        bd.size = 16;
        bd.name = "records-smaller";
        const r::BufferHandle smaller = dev->create_buffer(bd, std::span<const std::uint8_t>(zeros.data(), 16));
        r::TextureDesc td;
        td.width = kWords;
        td.height = 4;
        td.format = r::Format::RGBA32Uint;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        td.name = "record-words";
        const r::TextureHandle color = dev->create_texture(td);
        const std::uint32_t pitch = r::texture_copy_pitch(kWords * 16);
        r::BufferDesc rd;
        rd.size = std::uint64_t{pitch} * 4;
        rd.memory = r::MemoryKind::Readback;
        rd.usage = r::BufferUsage::CopyDest;
        rd.name = "record-words-readback";
        const r::BufferHandle readback = dev->create_buffer(rd);
        // the packed read first: the device's first pack starts at texel 0, so the record crosses the pack's first row too
        for (const bool packed : {true, false}) {
            const std::uint32_t push[4] = {kCrossing, packed ? 1u : 0u, 0, 0};
            run(*dev, [&](r::CommandList& cl) {
                const r::TextureBarrier to_target{color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
                cl.barrier({&to_target, 1}, {});
                cl.begin_render_pass(pass_into(color));
                cl.set_pipeline(p);
                cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, packed ? larger : data, 0);
                cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 1, packed ? data : smaller, 0);
                cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
                cl.draw(3, 1, 0, 0);
                cl.end_render_pass();
                const r::TextureBarrier to_copy{color, r::ResourceState::RenderTarget, r::ResourceState::CopySource};
                cl.barrier({&to_copy, 1}, {});
                cl.copy_texture_to_buffer(color, r::TextureRegion{}, readback, 0, pitch);
            });
            const auto* bytes = static_cast<const std::uint8_t*>(dev->map(readback));
            std::uint32_t equal = 0;
            bool seen[kWords][4] = {};
            for (std::uint32_t row = 0; row < 4; ++row) {
                for (std::uint32_t x = 0; x < kWords; ++x) {
                    std::uint32_t px[4];
                    std::memcpy(px, bytes + std::size_t{row} * pitch + std::size_t{x} * 16, sizeof px);
                    if (px[1] >= kWords || px[2] >= 4 || px[3] != 1u || seen[px[1]][px[2]]) continue;
                    seen[px[1]][px[2]] = true;
                    if (px[0] == words[(std::size_t{kCrossing} * kWords + px[1]) * 4 + px[2]]) ++equal;
                }
            }
            if (equal != kWords * 4) std::printf("    %s %s: %u of %u record components equal to the CPU's bytes\n", class_name(cls), packed ? "packed" : "own", equal, kWords * 4);
            JAGE_CHECK(equal == kWords * 4);
        }
        for (const r::BufferHandle b : {data, larger, smaller, readback}) dev->destroy(b);
        dev->destroy(color);
        dev->destroy(p);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// The pack texture made again larger and a buffer's record texture deleted and made again: both units bind the new names.
JAGE_TEST(gles, a_regrown_pack_and_a_deleted_record_texture_rebind_their_units) {
#if defined(JAGE_RHI_GLES)
    constexpr char fs_text[] = R"(#version 300 es
precision highp float;
precision highp int;
uniform highp usampler2D gRecords[2];
layout(std140) uniform JageRecordMap { uvec4 slots[12]; } gRecordMap;
layout(location = 0) out highp vec4 o;
uvec4 record(uint slot, uint texel) {
    uvec4 m = gRecordMap.slots[slot];
    uint t = m.y + texel;
    ivec2 c = ivec2(int(t % 2048u), int(t / 2048u));
    return m.x == 0u ? texelFetch(gRecords[0], c, 0) : texelFetch(gRecords[1], c, 0);
}
void main() { o = vec4(record(0u, 1u).x, 0u, record(1u, 0u).z, 255u) / 255.0; }
)";
    const r::ShaderBinding fs_bindings[] = {{"gRecords", r::BindingKind::Texture, g::kTableSet, g::kRecords, 2, false},
                                            {"JageRecordMap", r::BindingKind::ConstantBuffer, g::kTableSet, g::kRecordMapBlock, g::kRecordMapBytes, false},
                                            {"gOwn", r::BindingKind::StorageBuffer, g::kParameterSet, 0, 0, false},
                                            {"gPacked", r::BindingKind::StorageBuffer, g::kParameterSet, 1, 0, false}};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, fs_text, fs_bindings, "regrown-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        const auto storage_with = [&](std::size_t bytes, std::uint32_t word, std::uint32_t value, std::string_view name) {
            std::vector<std::uint32_t> words(bytes / 4, 0);
            words[word] = value;
            r::BufferDesc sb;
            sb.size = bytes;
            sb.usage = r::BufferUsage::Storage;
            sb.name = name;
            return dev->create_buffer(sb, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words.data()), bytes));
        };
        Target t(*dev, 1, 1);
        const auto draw = [&](r::BufferHandle own, r::BufferHandle packed) {
            run(*dev, [&](r::CommandList& cl) {
                open_pass(cl, t);
                cl.set_pipeline(p);
                cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, own, 0);
                cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 1, packed, 0);
                cl.draw(3, 1, 0, 0);
                close_pass(cl, t);
            });
            return t.read();
        };
        const r::BufferHandle own = storage_with(256, 4, 100, "regrown-own");
        const r::BufferHandle tiny = storage_with(16, 2, 50, "regrown-tiny");
        JAGE_CHECK(near(draw(own, tiny).data(), 100, 0, 50, 255));
        const std::uint32_t pack_before = r::gles_unit_texture(*dev, 1, g::kSlots2D), own_before = r::gles_unit_texture(*dev, 0, g::kSlots2D);
        // a packed buffer larger than the pack makes the pack again
        const r::BufferHandle huge = storage_with(48000 * 16, 4, 30, "regrown-huge");
        const r::BufferHandle large = storage_with(40000 * 16, 2, 70, "regrown-large");
        JAGE_CHECK(near(draw(huge, large).data(), 30, 0, 70, 255));
        std::printf("    %s: the regrown pack %s the old pack's GL name\n", class_name(cls), r::gles_unit_texture(*dev, 1, g::kSlots2D) == pack_before ? "takes" : "does not take");
        // the own buffer's record texture deleted with it; a new buffer's record texture can take its GL name
        JAGE_CHECK(near(draw(own, tiny).data(), 100, 0, 50, 255));
        dev->destroy(own);
        settle(*dev);
        const r::BufferHandle again = storage_with(256, 4, 200, "regrown-again");
        JAGE_CHECK(near(draw(again, tiny).data(), 200, 0, 50, 255));
        std::printf("    %s: the new record texture %s the deleted one's GL name\n", class_name(cls), r::gles_unit_texture(*dev, 0, g::kSlots2D) == own_before ? "takes" : "does not take");
        for (const r::BufferHandle b : {tiny, huge, large, again}) dev->destroy(b);
        dev->destroy(p);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A draw that packs no buffer leaves the pack's unit empty, whatever earlier draws packed; a parameter texture left unset leaves its unit empty.
JAGE_TEST(gles, a_unit_a_draw_does_not_fill_holds_nothing_for_records_and_parameters) {
#if defined(JAGE_RHI_GLES)
    constexpr char fs_text[] = R"(#version 300 es
precision highp float;
precision highp int;
uniform highp usampler2D gRecords[2];
layout(std140) uniform JageRecordMap { uvec4 slots[12]; } gRecordMap;
layout(location = 0) out highp vec4 o;
uvec4 record(uint slot, uint texel) {
    uvec4 m = gRecordMap.slots[slot];
    uint t = m.y + texel;
    ivec2 c = ivec2(int(t % 2048u), int(t / 2048u));
    return m.x == 0u ? texelFetch(gRecords[0], c, 0) : texelFetch(gRecords[1], c, 0);
}
void main() { o = vec4(record(0u, 1u).x, 0u, record(1u, 0u).z, 255u) / 255.0; }
)";
    const r::ShaderBinding fs_bindings[] = {{"gRecords", r::BindingKind::Texture, g::kTableSet, g::kRecords, 2, false},
                                            {"JageRecordMap", r::BindingKind::ConstantBuffer, g::kTableSet, g::kRecordMapBlock, g::kRecordMapBytes, false},
                                            {"gOwn", r::BindingKind::StorageBuffer, g::kParameterSet, 0, 0, false},
                                            {"gPacked", r::BindingKind::StorageBuffer, g::kParameterSet, 1, 0, false}};
    constexpr char param_text[] = R"(#version 300 es
precision highp float;
uniform highp sampler2D gParam;
layout(location = 0) out highp vec4 o;
void main() { o = textureLod(gParam, vec2(0.5), 0.0); }
)";
    const r::ShaderBinding param_bindings[] = {{"gParam", r::BindingKind::Texture, g::kParameterSet, 0, 1, false}};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, fs_text, fs_bindings, "unfilled-records-fs");
        auto param_fs = shader(*dev, r::ShaderStage::Fragment, param_text, param_bindings, "unfilled-param-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        const r::PipelineHandle records = dev->create_graphics_pipeline(pd);
        pd.fragment = param_fs.get();
        const r::PipelineHandle param = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(records.valid() && param.valid());
        const auto storage_with = [&](std::uint32_t word, std::uint32_t value, std::string_view name) {
            std::uint32_t words[64] = {};
            words[word] = value;
            r::BufferDesc sb;
            sb.size = sizeof words;
            sb.usage = r::BufferUsage::Storage;
            sb.name = name;
            return dev->create_buffer(sb, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words), sizeof words));
        };
        Target t(*dev, 1, 1);
        const r::BufferHandle own = storage_with(4, 100, "unfilled-own"), packed = storage_with(2, 50, "unfilled-packed");
        const auto draw = [&](bool both) {
            run(*dev, [&](r::CommandList& cl) {
                open_pass(cl, t);
                cl.set_pipeline(records);
                cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, own, 0);
                if (both) cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 1, packed, 0);
                cl.draw(3, 1, 0, 0);
                close_pass(cl, t);
            });
            return t.read();
        };
        JAGE_CHECK(near(draw(true).data(), 100, 0, 50, 255));
        const std::uint32_t pack = r::gles_unit_texture(*dev, 1, g::kSlots2D);
        JAGE_CHECK(pack != 0);
        // the own buffer alone: slot 1 reads the own record texture's first texel, and unit 1 holds no pack
        JAGE_CHECK(near(draw(false).data(), 100, 0, 0, 255));
        std::printf("    %s: the pack's unit holds texture %u after a draw that packs nothing (the pack is %u)\n", class_name(cls), r::gles_unit_texture(*dev, 1, g::kSlots2D), pack);
        JAGE_CHECK(r::gles_unit_texture(*dev, 1, g::kSlots2D) == 0 && r::gles_unit_texture(*dev, 0, g::kSlots2D) != 0);
        // a parameter texture: bound by one draw, left unset by the next
        const std::uint8_t red[] = {255, 0, 0, 255};
        const r::TextureHandle tex = texture_with(*dev, r::TextureType::Texture2D, 1, 1, red, r::BindlessResidency::Global, "unfilled-param");
        const auto param_draw = [&](bool set) {
            run(*dev, [&](r::CommandList& cl) {
                if (set) readable(cl, {tex});
                open_pass(cl, t);
                cl.set_pipeline(param);
                if (set) cl.set_parameter_texture(r::BindingKind::Texture, 0, tex, r::TextureRange{});
                cl.draw(3, 1, 0, 0);
                close_pass(cl, t);
            });
        };
        param_draw(true);
        JAGE_CHECK(near(t.read().data(), 255, 0, 0, 255) && r::gles_unit_texture(*dev, 0, g::kSlots2D) == r::gles_texture_name(*dev, tex));
        param_draw(false);
        std::printf("    %s: the parameter's unit holds texture %u after a draw that sets none\n", class_name(cls), r::gles_unit_texture(*dev, 0, g::kSlots2D));
        JAGE_CHECK(r::gles_unit_texture(*dev, 0, g::kSlots2D) == 0);
        dev->destroy(tex);
        for (const r::BufferHandle b : {own, packed}) dev->destroy(b);
        dev->destroy(records);
        dev->destroy(param);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A pass whose stream grows between its draws: the draw that grows it writes the slot map again into the new storage.
JAGE_TEST(gles, a_grown_stream_writes_the_maps_again) {
#if defined(JAGE_RHI_GLES)
    constexpr char fs_text[] = R"(#version 300 es
precision highp float;
precision highp int;
layout(std140) uniform JageSlotMap { uvec4 entries[68]; } gSlotMap;
layout(std140) uniform JagePush { uvec4 h0; uvec4 h1; } gPush;
layout(std140) uniform Big { vec4 v[1024]; } gBig;
uniform highp sampler2D gSlots2D[2];
layout(location = 0) out highp vec4 o;
void main() {
    uint e = gPush.h0.x;
    uint v = e < 256u ? gSlotMap.entries[e >> 2u][e & 3u] : 0u;
    vec4 c = v == 1u ? texture(gSlots2D[0], vec2(0.5)) : (v == 2u ? texture(gSlots2D[1], vec2(0.5)) : vec4(1.0));
    o = c * gBig.v[1023].x;
}
)";
    const r::ShaderBinding fs_bindings[] = {kSlotsBindings[0], kSlotsBindings[1], {"gSlots2D", r::BindingKind::Texture, g::kTableSet, g::kSlots2D, 2, false},
                                            {"Big", r::BindingKind::ConstantBuffer, g::kParameterSet, 0, 16384, false}};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        auto fs = shader(*dev, r::ShaderStage::Fragment, fs_text, fs_bindings, "big-block-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = s.vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.name = "big-block";
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        // an offset of 4 is aligned for no driver, so every draw copies the block's 16384 bytes into the stream
        std::vector<float> ones(16384 / 4 + 64, 1.0f);
        r::BufferDesc bd;
        bd.size = ones.size() * 4;
        bd.memory = r::MemoryKind::Upload;
        bd.usage = r::BufferUsage::Constant;
        bd.name = "big-block";
        const r::BufferHandle big = dev->create_buffer(bd);
        std::memcpy(dev->map(big), ones.data(), ones.size() * 4);
        Target t(*dev, 1, 1);
        const r::TextureHandle b_use[] = {s.b};
        const g::BindingCounts c = counted(*dev, [&](r::CommandList& cl) {
            readable(cl, {s.b});
            cl.use_resources(b_use, {});
            open_pass(cl, t);
            cl.set_pipeline(p);
            cl.set_bindless_window(0, 0);
            push(cl, {dev->bindless_index(s.b)});
            cl.set_parameter_buffer(r::BindingKind::ConstantBuffer, 0, big, 4);
            for (int i = 0; i < 40; ++i) cl.draw(3, 1, 0, 0);
            close_pass(cl, t);
        });
        print_counts(cls, "40 draws of 16 KiB", c);
        JAGE_CHECK(c.draws == 40 && c.slot_map_writes >= 2 && c.unit_binds <= 2);  // b and window 0's material entry
        JAGE_CHECK(near(t.read().data(), 0, 255, 0, 255));
        dev->destroy(big);
        dev->destroy(p);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A program without cube units after one with a cube unit: the slot map is written again and the cube handle reads white.
JAGE_TEST(gles, a_program_switch_to_another_split_rewrites_the_slot_map) {
#if defined(JAGE_RHI_GLES)
    std::string no_cube(kSlotsFs);
    const auto drop = [&](std::string_view what, std::string_view with) {
        const std::size_t at = no_cube.find(what);
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) no_cube.replace(at, what.size(), with);
    };
    drop("uniform highp samplerCube gSlotsCube[1];\n", "");
    drop("return texture(gSlotsCube[0], d);", "return vec4(1.0, 0.0, 0.0, 1.0);");
    const r::ShaderBinding bindings[] = {kSlotsBindings[0], kSlotsBindings[1], kSlotsBindings[2]};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        auto fs = shader(*dev, r::ShaderStage::Fragment, no_cube, bindings, "no-cube-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = s.vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.name = "no-cube";
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        Target t(*dev, 5, 1);
        const r::TextureHandle uses[] = {s.a, s.cube, s.b};
        const g::BindingCounts c = counted(*dev, [&](r::CommandList& cl) {
            readable(cl, {s.a, s.b, s.cube});
            cl.use_resources(uses, {});
            open_pass(cl, t);
            cl.set_pipeline(s.pipeline);
            cl.set_bindless_window(0, 0);
            push(cl, {dev->bindless_index(s.a), dev->bindless_index(s.b), dev->bindless_index(s.cube)});
            cl.draw(3, 1, 0, 0);
            cl.set_pipeline(p);
            push(cl, {dev->bindless_index(s.a), dev->bindless_index(s.b), dev->bindless_index(s.cube)});
            cl.draw(3, 1, 0, 0);
            close_pass(cl, t);
        });
        print_counts(cls, "a split switch", c);
        JAGE_CHECK(c.slot_map_writes == 2 && c.program_binds == 2);
        const std::vector<std::uint8_t> px = t.read();
        JAGE_CHECK(near(px.data() + 4, 0, 255, 0, 255) && near(px.data() + 8, 255, 255, 255, 255));
        dev->destroy(p);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// use_resources inside a pass adds a pass read: the next draw writes the slot map again and reads the texture.
JAGE_TEST(gles, use_resources_in_a_pass_rewrites_the_slot_map) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 2, 1);
        const r::TextureHandle a_use[] = {s.a}, b_use[] = {s.b};
        const g::BindingCounts c = counted(*dev, [&](r::CommandList& cl) {
            readable(cl, {s.a, s.b});
            cl.use_resources(a_use, {});
            open_pass(cl, t);
            cl.set_pipeline(s.pipeline);
            cl.set_bindless_window(0, 0);
            push(cl, {dev->bindless_index(s.a), dev->bindless_index(s.b)});
            cl.draw(3, 1, 0, 0);
            cl.use_resources(b_use, {});
            cl.draw(3, 1, 0, 0);
            close_pass(cl, t);
        });
        print_counts(cls, "use_resources between draws", c);
        JAGE_CHECK(c.slot_map_writes == 2);
        const std::vector<std::uint8_t> px = t.read();
        JAGE_CHECK(near(px.data(), 128, 128, 128, 255, 2) && near(px.data() + 4, 0, 255, 0, 255));
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A vertex capture between two draws binds its own program and ranges; the draw after it binds its program and maps again.
JAGE_TEST(gles, a_capture_between_draws_leaves_the_next_draw_correct) {
#if defined(JAGE_RHI_GLES)
    constexpr char vs_text[] = R"(#version 300 es
layout(location = 0) in vec3 position;
layout(std140) uniform JagePush { vec4 offset; } gPush;
out vec3 jage_capture_pos;
void main() {
    jage_capture_pos = position + gPush.offset.xyz;
    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
}
)";
    const r::ShaderBinding vs_bindings[] = {{"JagePush", r::BindingKind::PushConstants, g::kParameterSet, 0, 16, false}};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        auto vs = shader(*dev, r::ShaderStage::Vertex, vs_text, vs_bindings, "capture-vs");
        const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
        const r::VertexBufferLayout layouts[] = {{12, false, false}};
        const std::string_view outputs[] = {"jage_capture_pos"};
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.attributes = attrs;
        pd.vertex_buffers = layouts;
        pd.capture_outputs = outputs;
        pd.name = "capture";
        const r::PipelineHandle capture = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(capture.valid());
        const float positions[3] = {1.0f, 2.0f, 3.0f};
        r::BufferDesc in;
        in.size = sizeof positions;
        in.usage = r::BufferUsage::Vertex;
        const r::BufferHandle vb = dev->create_buffer(in, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(positions), sizeof positions));
        r::BufferDesc out;
        out.size = 16;
        out.usage = r::BufferUsage::Vertex;
        const r::BufferHandle ob = dev->create_buffer(out);
        Target t(*dev, 5, 1);
        const r::TextureHandle uses[] = {s.a, s.cube, s.b};
        const g::BindingCounts c = counted(*dev, [&](r::CommandList& cl) {
            s.draw(cl, t, uses);
            JAGE_CHECK(cl.capture_vertices(capture, {&vb, 1}, ob, 0, 0, 1));
            s.draw(cl, t, uses);
        });
        print_counts(cls, "draw, capture, draw", c);
        JAGE_CHECK(c.draws == 3 && c.program_binds == 3 && c.slot_map_writes == 2);  // the capture is a draw of its own program
        const std::vector<std::uint8_t> px = t.read();
        JAGE_CHECK(near(px.data(), 128, 128, 128, 255, 2) && near(px.data() + 4, 0, 255, 0, 255) && near(px.data() + 8, 0, 0, 255, 255) && near(px.data() + 12, 255, 255, 0, 255));
        for (const r::BufferHandle b : {vb, ob}) dev->destroy(b);
        dev->destroy(capture);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// Handles from 256 lie in windows of 16; the slots form of rhi/bindless.slang reads a window handle through entry 256 + (h & 15) and kInvalidBindless as white.
JAGE_TEST(gles, a_handle_above_256_maps_to_its_window_of_16) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        const r::Capabilities& caps = dev->capabilities();
        JAGE_CHECK(caps.window_handles == 16 && caps.window_first == 256 && r::bindless_windows(caps) == 4079);
        JAGE_CHECK(r::bindless_window(255, caps) == r::kBindlessGlobalWindow && g::slot_map_index(r::kInvalidBindless) == g::kSlotMapEntries);
        for (const std::uint32_t h : {256u, 271u, 272u, 256u + 5u * 16u + 3u, 65278u, 65534u})
            JAGE_CHECK(r::bindless_window(h, caps) == (h - 256) / 16 && g::slot_window(h) == (h - 256) / 16 && g::slot_map_index(h) == 256 + (h & 15));
        const jage::test::TempDir tmp("gles-window-of-16");
        const std::string source = jage::platform::join(tmp.path(), "window16.slang");
        JAGE_CHECK(jage::platform::write_text(source, "import bindless;\nstruct Push { uint4 h; };\nConstantBuffer<Push> gPush;\n[shader(\"fragment\")]\n"
                                                      "float4 fsWindow(float4 position : SV_Position) : SV_Target {\n"
                                                      "    float4 a = sample_bindless(gPush.h.x, 0u, float2(0.5, 0.5));\n"
                                                      "    float4 b = sample_bindless(gPush.h.y, 0u, float2(0.5, 0.5));\n"
                                                      "    return position.x < 1.0 ? a : b;\n}\n"));
        {
            jage::shaders::CompileRequest req;
            req.source_path = source;
            req.search_paths = {jage::platform::join(jage::shaders::engine_library_path(), "rhi"), tmp.path()};
            req.entry = "fsWindow";
            req.stage = jage::shaders::Stage::Fragment;
            req.target = jage::shaders::Target::GlslEs;
            const jage::shaders::CompileResult res = jage::shaders::compile(req);
            if (!res.ok) std::printf("    %s\n", res.diagnostics.c_str());
        }
        std::vector<r::ShaderBinding> bindings;
        auto fs = r::testing::flat_shader(*dev, jage::shaders::Target::GlslEs, "fsWindow", r::ShaderStage::Fragment, bindings, nullptr, source);
        JAGE_CHECK(fs != nullptr);
        if (fs == nullptr) return;
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.name = "window-of-16";
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        const std::uint8_t red[] = {255, 0, 0, 255};
        const r::TextureHandle w = texture_with(*dev, r::TextureType::Texture2D, 1, 1, red, r::BindlessResidency::Window, "window-of-16");
        const std::uint32_t alias = dev->bindless_alias(dev->bindless_index(w), 5);
        JAGE_CHECK(alias == 256 + 5 * 16 && r::bindless_window(alias, caps) == 5);
        Target t(*dev, 2, 1);
        run(*dev, [&](r::CommandList& cl) {
            readable(cl, {w});
            slots_pass(cl, t, p, 5, {alias, r::kInvalidBindless}, {});
        });
        const std::vector<std::uint8_t> px = t.read();
        if (!near(px.data(), 255, 0, 0, 255) || !near(px.data() + 4, 255, 255, 255, 255)) { print_px("window entry", px.data()); print_px("kInvalidBindless", px.data() + 4); }
        JAGE_CHECK(near(px.data(), 255, 0, 0, 255) && near(px.data() + 4, 255, 255, 255, 255));
        dev->destroy(w);
        dev->destroy(p);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A declared texture is read through its alias in the global range, a slot of its own; undeclared the alias reads white, and a texture
// declared many times is one read.
JAGE_TEST(gles, a_declared_texture_is_read_through_its_global_alias) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 5, 1);
        const std::uint32_t alias = dev->bindless_alias(dev->bindless_index(s.material), r::kBindlessGlobalWindow);
        JAGE_CHECK(alias < g::kGlobalHandles && alias != dev->bindless_index(s.material));
        // window 1 holds nothing: the yellow texture reaches the draw through the global alias only
        const auto frame = [&](std::span<const r::TextureHandle> uses) {
            run(*dev, [&](r::CommandList& cl) {
                readable(cl, {s.material});
                slots_pass(cl, t, s.pipeline, 1, {r::kInvalidBindless, alias, r::kInvalidBindless, r::kInvalidBindless, alias}, uses);
            });
            return t.read();
        };
        const std::uint64_t skipped = r::gles_stats(*dev).draws_skipped;
        std::vector<std::uint8_t> px = frame({});
        if (!near(px.data() + 4, 255, 255, 255, 255)) print_px("undeclared", px.data() + 4);
        JAGE_CHECK(near(px.data() + 4, 255, 255, 255, 255) && near(px.data() + 16, 255, 255, 255, 255));
        const r::TextureHandle once[] = {s.material};
        px = frame(once);
        if (!near(px.data() + 4, 255, 255, 0, 255)) print_px("declared", px.data() + 4);
        JAGE_CHECK(near(px.data() + 4, 255, 255, 0, 255) && near(px.data() + 16, 255, 255, 0, 255) && near(px.data(), 255, 255, 255, 255));
        r::GlesUnit u[16];
        JAGE_CHECK(r::gles_bound_units(*dev, u, 16) == 11 && u[0].texture == r::gles_texture_name(*dev, s.material));
        // the program has 10 2D units: eleven declarations of one texture still draw
        const std::vector<r::TextureHandle> many(11, s.material);
        px = frame(many);
        JAGE_CHECK(near(px.data() + 4, 255, 255, 0, 255) && r::gles_stats(*dev).draws_skipped == skipped);
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A stage takes gPush, JageSlotMap and JageRecordMap besides its parameter blocks: one over the driver's limit is refused and named.
JAGE_TEST(gles, a_stage_over_the_uniform_block_limit_is_refused) {
#if defined(JAGE_RHI_GLES)
    constexpr char fs_text[] = R"(#version 300 es
precision highp float;
layout(std140) uniform P0 { vec4 a; } gP0;
layout(std140) uniform P1 { vec4 b; } gP1;
layout(location = 0) out highp vec4 o;
void main() { o = gP0.a + gP1.b; }
)";
    const r::ShaderBinding two[] = {{"P0", r::BindingKind::ConstantBuffer, g::kParameterSet, 0, 16, false}, {"P1", r::BindingKind::ConstantBuffer, g::kParameterSet, 1, 16, false}};
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, fs_text, two, "two-blocks-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.name = "two-blocks";
        r::gles_limit_uniform_blocks(*dev, 12, 5);
        const r::PipelineHandle fits = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(fits.valid());
        dev->destroy(fits);
        r::gles_limit_uniform_blocks(*dev, 12, 4);
        pd.name = "two-blocks-over";
        RhiErrors refused;
        JAGE_CHECK(!dev->create_graphics_pipeline(pd).valid());
        JAGE_CHECK(refused.has("two-blocks-over") && refused.has("fragment stage takes 5 uniform blocks") && refused.has("the driver allows 4"));
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// ETC2, EAC and ASTC on both classes: texels match JAGE's decoders at 64x40 created with data, at 64x14 copied at a padded pitch (partial
// block rows, columns for 5x5 and 6x6) and at 64x40 copied in two bands split at a block row, as the streamed uploads send them.
JAGE_TEST(gles, compressed_formats_sample_as_the_software_decoders_do) {
#if defined(JAGE_RHI_GLES)
    const r::Format etc2[] = {r::Format::Etc2Rgb8Srgb, r::Format::Etc2Rgb8Unorm, r::Format::Etc2Rgba8Srgb, r::Format::Etc2Rgba8Unorm, r::Format::EacR11Unorm, r::Format::EacRg11Unorm};
    const r::Format astc[] = {r::Format::ASTC4x4Unorm, r::Format::ASTC4x4Srgb, r::Format::ASTC5x5Unorm, r::Format::ASTC5x5Srgb, r::Format::ASTC6x6Unorm, r::Format::ASTC6x6Srgb, r::Format::ASTC8x8Unorm, r::Format::ASTC8x8Srgb};
    const auto source = [](std::uint32_t w, std::uint32_t h, bool srgb) {
        jage::assets::Image img;
        img.width = w; img.height = h; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = srgb;
        img.pixels.resize(static_cast<std::size_t>(w) * h * 4);
        std::uint32_t noise = 0x9E3779B9u;
        for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
            noise = noise * 1664525u + 1013904223u;
            std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(y) * w + x) * 4;
            px[0] = static_cast<std::uint8_t>(x * 4);
            px[1] = static_cast<std::uint8_t>(y * 6 + ((x / 9 + y / 7) % 2 ? 40 : 0));
            px[2] = static_cast<std::uint8_t>(x < w / 2 ? 30 + (noise >> 27) : 220 - (noise >> 26));
            px[3] = static_cast<std::uint8_t>(x * 2 + 120);
        }
        return img;
    };
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        std::vector<r::Format> formats(std::begin(etc2), std::end(etc2));
        for (const r::Format f : etc2) JAGE_CHECK(dev->supports_format(f, r::TextureUsage::Sampled));
        for (const r::Format f : astc) {
            if (dev->supports_format(f, r::TextureUsage::Sampled)) formats.push_back(f);
            else std::printf("    %s %s: the driver does not list it, not sampled\n", class_name(cls), std::string(r::format_name(f)).c_str());
        }
        for (const r::Format f : formats) {
            JAGE_CHECK(!dev->supports_format(f, r::TextureUsage::RenderTarget) && !dev->supports_format(f, r::TextureUsage::Storage));
            for (const int mode : {0, 1, 2}) {
                const std::uint32_t w = 64, h = mode == 1 ? 14u : 40u;
                const bool staged = mode != 0, banded = mode == 2;
                const std::string name = std::string(class_name(cls)) + " " + std::string(r::format_name(f)) + " " + std::to_string(w) + "x" + std::to_string(h) + (banded ? " in bands" : staged ? " staged" : "");
                const bool srgb = r::format_is_srgb(f);
                const jage::assets::Image src = source(w, h, srgb);
                std::vector<std::uint8_t> blocks;
                jage::assets::Image soft;
                std::string error;
                const bool encoded = jage::assets::encode_texture(src, jage::assets::TextureRole::Color, f, 1, blocks, error) && jage::assets::decode_texture(f, w, h, blocks, soft, error);
                if (!encoded && r::format_is_astc(f) && !jage::assets::astc_encoder_available()) { std::printf("    %s: a build without the ASTC encoder, skipped\n", name.c_str()); continue; }
                if (!encoded) std::printf("    %s: %s\n", name.c_str(), error.c_str());
                JAGE_CHECK(encoded);
                if (!encoded) continue;
                r::TextureDesc td;
                td.width = w; td.height = h;
                td.format = f;
                td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
                td.name = "gl-compressed";
                const r::TextureHandle tex = staged ? dev->create_texture(td) : dev->create_texture(td, blocks);
                if (staged) {
                    // the streamed path: rows of blocks at a pitch wider than the row, repacked by the device
                    const std::uint32_t row = (w + r::format_block_width(f) - 1) / r::format_block_width(f) * r::format_bytes_per_block(f);
                    const std::uint32_t rows = (h + r::format_block_height(f) - 1) / r::format_block_height(f);
                    const std::uint32_t pitch = r::texture_copy_pitch(row + 16);
                    std::vector<std::uint8_t> padded(static_cast<std::size_t>(pitch) * rows, 0xEE);
                    for (std::uint32_t y = 0; y < rows; ++y) std::memcpy(padded.data() + std::size_t{y} * pitch, blocks.data() + std::size_t{y} * row, row);
                    r::BufferDesc bd;
                    bd.size = padded.size(); bd.memory = r::MemoryKind::Upload; bd.usage = r::BufferUsage::CopySource; bd.name = "gl-compressed-staging";
                    const r::BufferHandle staging = dev->create_buffer(bd, padded);
                    dev->begin_frame();
                    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "gl-compressed-copy");
                    cl->begin();
                    const r::TextureBarrier to_dest[] = {{tex, r::ResourceState::Common, r::ResourceState::CopyDest}};
                    cl->barrier(to_dest, {});
                    if (banded) {
                        const std::uint32_t split = rows / 2, top = split * r::format_block_height(f);
                        r::TextureRegion first, second;
                        first.width = second.width = w;
                        first.height = top;
                        second.y = top;
                        second.height = h - top;
                        cl->copy_buffer_to_texture(staging, 0, pitch, tex, first);
                        cl->copy_buffer_to_texture(staging, std::uint64_t{split} * pitch, pitch, tex, second);
                    } else {
                        cl->copy_buffer_to_texture(staging, 0, pitch, tex, r::TextureRegion{});
                    }
                    const r::TextureBarrier to_read[] = {{tex, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}};
                    cl->barrier(to_read, {});
                    cl->end();
                    r::CommandList* lists[] = {cl};
                    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
                    dev->destroy_command_list(cl);
                    dev->end_frame();
                    dev->destroy(staging);
                }
                std::vector<std::uint8_t> out;
                const bool rendered = r::render_texture_texels(*dev, tex, w, h, out, error);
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
            }
        }
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// The surface's loss as the player meets it: a swapchain destroyed after its presents and a new one made, each with its own EGL surface on the
// one context; a pipeline and a texture made before draw into the new surface, and the device is not lost.
JAGE_TEST(gles, a_swapchain_remade_after_its_surface_went_presents_on_the_same_context) {
#if defined(JAGE_RHI_GLES)
    constexpr char green_fs[] = R"(#version 300 es
precision highp float;
layout(location = 0) out highp vec4 o;
void main() { o = vec4(0.0, 1.0, 0.0, 1.0); }
)";
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, green_fs, {}, "green-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.name = "green";
        const r::PipelineHandle green = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(green.valid());
        r::SwapchainDesc sd;
        sd.headless = true;
        sd.width = 16;
        sd.height = 16;
        sd.format = r::Format::RGBA8Unorm;
        const auto frame = [&](r::SwapchainHandle sc, bool draw) {
            dev->begin_frame();
            const r::TextureHandle img = dev->acquire_image(sc);
            run(*dev, [&](r::CommandList& cl) {
                const r::TextureBarrier tb{img, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
                cl.barrier({&tb, 1}, {});
                r::RenderPassDesc rp = pass_into(img);
                rp.colors[0].clear[0] = 1.0f;
                rp.colors[0].clear[3] = 1.0f;
                cl.begin_render_pass(rp);
                if (draw) {
                    cl.set_pipeline(green);
                    cl.draw(3, 1, 0, 0);
                }
                cl.end_render_pass();
            });
            dev->present(sc);
            dev->end_frame();
        };
        const r::SwapchainHandle lost = dev->create_swapchain(sd);
        JAGE_CHECK(lost.valid());
        for (int i = 0; i < 2; ++i) frame(lost, false);
        dev->wait_idle();
        dev->destroy_swapchain(lost);
        const r::SwapchainHandle back = dev->create_swapchain(sd);
        JAGE_CHECK(back.valid());
        for (int i = 0; i < 2; ++i) frame(back, true);
        dev->wait_idle();
        JAGE_CHECK(dev->lost_reason().empty() && dev->gpu_errors() == 0);
        std::vector<std::uint8_t> px;
        std::uint32_t w = 0, h = 0;
        JAGE_CHECK(r::gles_swapchain_pixels(*dev, back, px, w, h) && w == 16 && h == 16 && px.size() == std::size_t{16} * 16 * 4);
        if (px.size() == std::size_t{16} * 16 * 4) {
            if (!near(px.data() + (8 * 16 + 8) * 4, 0, 255, 0, 255)) print_px(class_name(cls), px.data() + (8 * 16 + 8) * 4);
            JAGE_CHECK(near(px.data() + (8 * 16 + 8) * 4, 0, 255, 0, 255));  // the pipeline made before the loss drew into the new surface
        }
        dev->destroy_swapchain(back);
        dev->destroy(green);
        dev->wait_idle();
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// ---- link workers (manual 08, "OpenGL ES device", link workers) ----
#if defined(JAGE_RHI_GLES)
namespace {

// A fault switch set while it lives.
struct FaultSwitch {
    const char* name;
    FaultSwitch(const char* n, const char* value) : name(n) { JAGE_CHECK(jage::platform::set_env(n, value)); }
    ~FaultSwitch() { (void)jage::platform::unset_env(name); }
    FaultSwitch(const FaultSwitch&) = delete;
    FaultSwitch& operator=(const FaultSwitch&) = delete;
};

// The rhi lines of one severity emitted while it lives, from any thread.
struct RhiLines {
    jage::core::Severity severity;
    mutable std::mutex mutex;
    std::vector<std::string> lines;
    explicit RhiLines(jage::core::Severity s) : severity(s) { jage::core::set_diagnostic_listener(&listen, this, nullptr); }
    ~RhiLines() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    RhiLines(const RhiLines&) = delete;
    RhiLines& operator=(const RhiLines&) = delete;
    static void listen(const jage::core::Diagnostic& d, void* user, void*) {
        auto* self = static_cast<RhiLines*>(user);
        if (d.severity != self->severity || d.subsystem != "rhi") return;
        const std::lock_guard lock(self->mutex);
        self->lines.emplace_back(d.message);
    }
    [[nodiscard]] std::size_t count(std::string_view part) const {
        const std::lock_guard lock(mutex);
        return static_cast<std::size_t>(std::count_if(lines.begin(), lines.end(), [&](const std::string& l) { return l.find(part) != std::string::npos; }));
    }
};

// A slots program of its own: kSlotsFs and a comment line `n`, so its text and program differ and it draws SlotsScene's pixels.
std::unique_ptr<r::ShaderObject> slots_variant(r::Device& dev, int n) {
    const std::string text = std::string(kSlotsFs) + "// variant " + std::to_string(n) + "\n";
    return shader(dev, r::ShaderStage::Fragment, text, kSlotsBindings, "slots-fs-" + std::to_string(n));
}
r::PipelineHandle slots_pipeline(r::Device& dev, const r::ShaderObject& vs, const r::ShaderObject& fs) {
    r::GraphicsPipelineDesc pd;
    pd.vertex = &vs;
    pd.fragment = &fs;
    pd.raster.cull = r::CullMode::None;
    pd.name = "slots-variant";
    return dev.create_graphics_pipeline(pd);
}
// A create under rhi::UncountedCompiles, the lane of the replay beside play, on its own thread.
std::thread replay_create(r::Device& dev, const r::ShaderObject& vs, const r::ShaderObject& fs, r::PipelineHandle& out, std::atomic<int>& order, int& at) {
    return std::thread([&dev, &vs, &fs, &out, &order, &at] {
        const r::UncountedCompiles replay;
        out = slots_pipeline(dev, vs, fs);
        at = ++order;
    });
}
// `p` draws SlotsScene's pixels: green through the global handle, yellow through the window alias.
bool draws_slots(r::Device& dev, SlotsScene& s, r::PipelineHandle p) {
    Target t(dev, 5, 1);
    const r::TextureHandle uses[] = {s.a, s.cube, s.b};
    run(dev, [&](r::CommandList& cl) { s.draw(cl, t, uses, p); });
    const std::vector<std::uint8_t> px = t.read();
    return near(px.data() + 4, 0, 255, 0, 255) && near(px.data() + 12, 255, 255, 0, 255);
}
// The delay of a replay link in its worker: every state the lane tests wait for comes well within it.
constexpr char kHoldMs[] = "2000";
// Waits until the workers hold `held` jobs and `queued` wait in the lanes; false after one line naming `what` when that never comes within 20 s.
bool reach(const r::Device& dev, std::uint32_t held, std::uint32_t queued, const char* what) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    r::GlesStats st = r::gles_stats(dev);
    while (st.link_jobs_held != held || st.link_jobs_queued != queued) {
        if (std::chrono::steady_clock::now() > until) {
            std::printf("    %s never came: %u held and %u queued, wanted %u and %u\n", what, st.link_jobs_held, st.link_jobs_queued, held, queued);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        st = r::gles_stats(dev);
    }
    return true;
}

}  // namespace
#endif

// Four threads create eight programs: the two workers link them, jage-gl makes no compile or link call, and every program draws.
JAGE_TEST(gles, programs_link_on_the_workers_and_the_gl_thread_makes_no_link_call) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        JAGE_CHECK(s.pipeline.valid());
        std::vector<std::unique_ptr<r::ShaderObject>> fs;
        for (int i = 0; i < 8; ++i) fs.push_back(slots_variant(*dev, i));
        const r::GlesStats before = r::gles_stats(*dev);
        r::PipelineHandle made[8];
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t)
            threads.emplace_back([&, t] { for (int k = 0; k < 2; ++k) made[t * 2 + k] = slots_pipeline(*dev, *s.vs, *fs[static_cast<std::size_t>(t * 2 + k)]); });
        for (std::thread& t : threads) t.join();
        const r::GlesStats after = r::gles_stats(*dev);
        std::printf("    %s: %llu on workers, %llu inline, GL thread %lld ns in link calls, %u workers\n", class_name(cls), static_cast<unsigned long long>(after.links_on_workers - before.links_on_workers),
                    static_cast<unsigned long long>(after.links_inline), static_cast<long long>(after.link_call_ns), after.link_workers);
        JAGE_CHECK(after.links_on_workers - before.links_on_workers == 8 && after.links_inline == 0 && after.link_call_ns == 0 && after.link_workers == 1);
        for (const r::PipelineHandle p : made) {
            JAGE_CHECK(p.valid() && draws_slots(*dev, s, p));
            dev->destroy(p);
        }
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A replay link held in its worker (JAGE_GLES_LINK_DELAY_MS): ten submits complete with their fences before its create returns.
JAGE_TEST(gles, frames_complete_while_a_replay_link_is_in_flight) {
#if defined(JAGE_RHI_GLES)
    const FaultSwitch delay("JAGE_GLES_LINK_DELAY_MS", kHoldMs);
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        Target t(*dev, 5, 1);
        const auto fs = slots_variant(*dev, 20);
        std::atomic<int> order{0};
        int replay_at = 0;
        r::PipelineHandle p;
        std::thread replay = replay_create(*dev, *s.vs, *fs, p, order, replay_at);
        JAGE_CHECK(reach(*dev, 1, 0, "the replay link held in its worker"));
        const r::TextureHandle uses[] = {s.a, s.cube, s.b};
        for (int i = 0; i < 10; ++i) run(*dev, [&](r::CommandList& cl) { s.draw(cl, t, uses); });
        const int frames_at = ++order;
        replay.join();
        std::printf("    %s: ten frames done %s the replay create\n", class_name(cls), frames_at < replay_at ? "before" : "after");
        JAGE_CHECK(frames_at < replay_at && p.valid());
        dev->destroy(p);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// One replay link held in its worker and one queued: a needed create returns before the first of them, linked on the needed lane.
JAGE_TEST(gles, a_needed_program_does_not_wait_for_a_replay_link) {
#if defined(JAGE_RHI_GLES)
    const FaultSwitch delay("JAGE_GLES_LINK_DELAY_MS", kHoldMs);
    const FaultSwitch two("JAGE_GLES_LINK_WORKERS", "2");  // the needed lane's own worker
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        const auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        const auto fs0 = slots_variant(*dev, 30), fs1 = slots_variant(*dev, 31), fs2 = slots_variant(*dev, 32);
        std::atomic<int> order{0};
        int at0 = 0, at1 = 0;
        r::PipelineHandle p0, p1;
        std::thread a = replay_create(*dev, *vs, *fs0, p0, order, at0);
        JAGE_CHECK(reach(*dev, 1, 0, "the first replay link held"));
        std::thread b = replay_create(*dev, *vs, *fs1, p1, order, at1);
        JAGE_CHECK(reach(*dev, 1, 1, "the second replay link queued"));
        const r::PipelineHandle needed = slots_pipeline(*dev, *vs, *fs2);
        const int needed_at = ++order;
        a.join();
        b.join();
        const r::GlesStats st = r::gles_stats(*dev);
        std::printf("    %s: needed create returned %d of 3, %llu needed links\n", class_name(cls), needed_at, static_cast<unsigned long long>(st.links_needed));
        JAGE_CHECK(needed.valid() && p0.valid() && p1.valid() && needed_at == 1 && st.links_needed == 1 && st.links_on_workers == 3);
        for (const r::PipelineHandle p : {needed, p0, p1}) dev->destroy(p);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// Three replay programs queued behind a delayed one: a needed create of the third moves its job to the needed lane and returns before the second.
JAGE_TEST(gles, a_needed_request_for_a_queued_replay_program_moves_it_ahead) {
#if defined(JAGE_RHI_GLES)
    const FaultSwitch delay("JAGE_GLES_LINK_DELAY_MS", kHoldMs);
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        const auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        std::vector<std::unique_ptr<r::ShaderObject>> fs;
        for (int i = 0; i < 4; ++i) fs.push_back(slots_variant(*dev, 40 + i));
        std::atomic<int> order{0};
        int at[4] = {};
        r::PipelineHandle replayed[4];
        std::vector<std::thread> threads;
        for (std::size_t i = 0; i < 4; ++i) {
            threads.push_back(replay_create(*dev, *vs, *fs[i], replayed[i], order, at[i]));
            JAGE_CHECK(reach(*dev, 1, static_cast<std::uint32_t>(i), "the replay links held and queued in order"));
        }
        const r::PipelineHandle needed = slots_pipeline(*dev, *vs, *fs[3]);
        const int needed_at = ++order;
        for (std::thread& t : threads) t.join();
        const r::GlesStats st = r::gles_stats(*dev);
        std::printf("    %s: the needed create of the third returned %d, the second replay create %d\n", class_name(cls), needed_at, at[2]);
        JAGE_CHECK(needed.valid() && needed_at < at[2] && st.links_needed == 1 && st.links_on_workers == 4);
        for (const r::PipelineHandle p : replayed) JAGE_CHECK(p.valid());
        dev->destroy(needed);
        for (const r::PipelineHandle p : replayed) dev->destroy(p);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// With one worker it takes the needed lane first and the replay lane after it.
JAGE_TEST(gles, one_worker_serves_both_lanes) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        const auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        const auto fs0 = slots_variant(*dev, 50), fs1 = slots_variant(*dev, 51);
        std::atomic<int> order{0};
        int replay_at = 0;
        r::PipelineHandle replayed;
        std::thread replay = replay_create(*dev, *vs, *fs0, replayed, order, replay_at);
        const r::PipelineHandle needed = slots_pipeline(*dev, *vs, *fs1);
        replay.join();
        const r::GlesStats st = r::gles_stats(*dev);
        JAGE_CHECK(replayed.valid() && needed.valid() && st.link_workers == 1 && st.links_on_workers == 2 && st.links_inline == 0);
        dev->destroy(replayed);
        dev->destroy(needed);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A display that refuses a shared context, and a device whose capability link_worker is off: no worker, one Info with the reason, programs link on jage-gl.
JAGE_TEST(gles, without_a_worker_programs_link_on_the_gl_thread) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        {
            const FaultSwitch refuse("JAGE_GLES_SHARED_CONTEXT_FAILS", "1");
            const RhiLines info(jage::core::Severity::Info);
            std::unique_ptr<r::Device> dev = make_device(cls);
            if (dev == nullptr) return;
            SlotsScene s(*dev);
            const r::GlesStats st = r::gles_stats(*dev);
            JAGE_CHECK(dev->capabilities().link_worker && st.link_workers == 0 && st.links_on_workers == 0 && st.links_inline == 1);
            JAGE_CHECK(info.count("gles: no link worker (the display refuses a shared context") == 1);
            JAGE_CHECK(s.pipeline.valid() && draws_slots(*dev, s, s.pipeline));
        }
        const RhiLines info(jage::core::Severity::Info);
        std::unique_ptr<r::Device> dev = make_device(cls, {}, {"link_worker"});
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return;
        SlotsScene s(*dev);
        const r::GlesStats st = r::gles_stats(*dev);
        JAGE_CHECK(!dev->capabilities().link_worker && st.link_workers == 0 && st.links_on_workers == 0 && st.links_inline == 1);
        JAGE_CHECK(info.count("gles: no link worker (the capability link_worker is off)") == 1);
        JAGE_CHECK(s.pipeline.valid() && draws_slots(*dev, s, s.pipeline));
    }
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A device made and destroyed without a pipeline (a facts probe is one) starts no worker.
JAGE_TEST(gles, a_device_that_links_nothing_starts_no_worker) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        const r::GlesStats st = r::gles_stats(*dev);
        JAGE_CHECK(dev->capabilities().link_worker && st.link_workers == 0 && st.link_worker_start_ns == 0);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A handover the adoption check refuses: one Warning, the workers retire, the queued replay program and the refused one link on jage-gl and draw.
JAGE_TEST(gles, a_refused_handover_retires_the_workers_and_links_inline) {
#if defined(JAGE_RHI_GLES)
    const FaultSwitch refuse("JAGE_GLES_HANDOVER_FAILS", "1");
    const FaultSwitch delay("JAGE_GLES_LINK_DELAY_MS", kHoldMs);
    for (const r::DeviceClass cls : kClasses) {
        const RhiLines warnings(jage::core::Severity::Warning);
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        const auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        const auto fs0 = slots_variant(*dev, 60), fs1 = slots_variant(*dev, 61);
        std::atomic<int> order{0};
        int at0 = 0, at1 = 0;
        r::PipelineHandle p0, p1;
        std::thread a = replay_create(*dev, *vs, *fs0, p0, order, at0);
        JAGE_CHECK(reach(*dev, 1, 0, "the first replay link held"));
        std::thread b = replay_create(*dev, *vs, *fs1, p1, order, at1);
        JAGE_CHECK(reach(*dev, 1, 1, "the second replay link queued behind it"));
        a.join();
        b.join();
        const r::GlesStats st = r::gles_stats(*dev);
        std::printf("    %s: %llu handovers refused, %llu linked inline, %u workers after\n", class_name(cls), static_cast<unsigned long long>(st.handovers_refused),
                    static_cast<unsigned long long>(st.links_inline), st.link_workers);
        JAGE_CHECK(st.handovers_refused >= 1 && st.link_workers == 0 && st.links_on_workers == 0 && st.links_inline >= 2 && dev->capabilities().link_worker);
        JAGE_CHECK(warnings.count("is not linked in the GL thread's context") == 1);
        SlotsScene s(*dev);
        JAGE_CHECK(p0.valid() && p1.valid() && draws_slots(*dev, s, p0) && draws_slots(*dev, s, p1));
        dev->destroy(p0);
        dev->destroy(p1);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A fragment stage with an undefined name: the worker's link fails with the driver's log, and the next program links on the worker.
JAGE_TEST(gles, a_program_that_does_not_link_on_a_worker_fails_with_its_log) {
#if defined(JAGE_RHI_GLES)
    constexpr char broken_fs[] = R"(#version 300 es
precision highp float;
layout(location = 0) out highp vec4 o;
void main() { o = jage_undefined_colour; }
)";
    for (const r::DeviceClass cls : kClasses) {
        // a validating driver may report the compile error as a debug message: this device does not validate
        std::unique_ptr<r::Device> dev = make_device(cls, {}, {}, false);
        if (dev == nullptr) return;
        const auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        const auto bad = shader(*dev, r::ShaderStage::Fragment, broken_fs, {}, "broken-fs");
        const auto good = slots_variant(*dev, 70);
        RhiErrors errors;
        const r::PipelineHandle refused = slots_pipeline(*dev, *vs, *bad);
        std::printf("    %s: %s", class_name(cls), errors.text.c_str());
        JAGE_CHECK(!refused.valid() && errors.has("full-vs + broken-fs does not link: ") && errors.has("jage_undefined_colour"));
        const r::PipelineHandle p = slots_pipeline(*dev, *vs, *good);
        const r::GlesStats st = r::gles_stats(*dev);
        JAGE_CHECK(p.valid() && st.links_on_workers == 1 && st.links_inline == 0 && st.link_workers == 1);
        dev->destroy(p);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A loss while one replay link is held in a worker and one is queued: both creates return invalid and the device reports the loss.
JAGE_TEST(gles, a_lost_context_answers_the_links_in_the_lanes) {
#if defined(JAGE_RHI_GLES)
    const FaultSwitch delay("JAGE_GLES_LINK_DELAY_MS", kHoldMs);
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        const auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        const auto fs0 = slots_variant(*dev, 80), fs1 = slots_variant(*dev, 81);
        RhiErrors errors;
        std::atomic<int> order{0};
        int at0 = 0, at1 = 0;
        r::PipelineHandle p0, p1;
        std::thread a = replay_create(*dev, *vs, *fs0, p0, order, at0);
        JAGE_CHECK(reach(*dev, 1, 0, "the first replay link held"));
        std::thread b = replay_create(*dev, *vs, *fs1, p1, order, at1);
        JAGE_CHECK(reach(*dev, 1, 1, "the second replay link queued"));
        r::gles_mark_lost(*dev);
        a.join();
        b.join();
        std::printf("    %s: %s", class_name(cls), errors.text.c_str());
        JAGE_CHECK(!p0.valid() && !p1.valid() && !dev->lost_reason().empty());
        JAGE_CHECK(errors.has("the GL context was lost while the program linked"));
        dev.reset();
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// Three devices in a row link two programs each on their workers and end them when destroyed.
JAGE_TEST(gles, devices_end_their_workers) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        for (int round = 0; round < 3; ++round) {
            std::unique_ptr<r::Device> dev = make_device(cls);
            if (dev == nullptr) return;
            const auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
            const auto fs0 = slots_variant(*dev, 90), fs1 = slots_variant(*dev, 91);
            r::PipelineHandle p0, p1;
            std::thread a([&] { p0 = slots_pipeline(*dev, *vs, *fs0); });
            std::thread b([&] { p1 = slots_pipeline(*dev, *vs, *fs1); });
            a.join();
            b.join();
            const r::GlesStats st = r::gles_stats(*dev);
            JAGE_CHECK(p0.valid() && p1.valid() && st.links_on_workers == 2 && st.link_workers == 1);
            dev->destroy(p0);
            dev->destroy(p1);
        }
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// Two threads flush while four programs link, then one more flush: a second device in the folder takes every program from a binary.
JAGE_TEST(gles, a_flush_beside_links_and_a_second_flush_leave_a_whole_archive) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        const jage::test::TempDir dir("gles-flush");
        {
            std::unique_ptr<r::Device> dev = make_device(cls, dir.path());
            if (dev == nullptr) return;
            if (!dev->capabilities().program_binaries) { std::printf("    %s: GL_NUM_PROGRAM_BINARY_FORMATS is 0: skipped\n", class_name(cls)); continue; }
            const auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
            std::vector<std::unique_ptr<r::ShaderObject>> fs;
            for (int i = 0; i < 4; ++i) fs.push_back(slots_variant(*dev, 100 + i));
            r::PipelineHandle made[4];
            std::vector<std::thread> threads;
            for (int t = 0; t < 2; ++t) threads.emplace_back([&, t] { for (int k = 0; k < 2; ++k) made[t * 2 + k] = slots_pipeline(*dev, *vs, *fs[static_cast<std::size_t>(t * 2 + k)]); });
            for (int t = 0; t < 2; ++t) threads.emplace_back([&] { for (int k = 0; k < 4; ++k) dev->pipeline_cache_flush(); });
            for (std::thread& t : threads) t.join();
            dev->pipeline_cache_flush();
            for (const r::PipelineHandle p : made) {
                JAGE_CHECK(p.valid());
                dev->destroy(p);
            }
        }
        std::unique_ptr<r::Device> dev = make_device(cls, dir.path());
        JAGE_CHECK(dev != nullptr);
        if (dev == nullptr) return;
        const auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        const r::GlesStats before = r::gles_stats(*dev);
        for (int i = 0; i < 4; ++i) {
            const auto fs = slots_variant(*dev, 100 + i);
            const r::PipelineHandle p = slots_pipeline(*dev, *vs, *fs);
            JAGE_CHECK(p.valid());
            dev->destroy(p);
        }
        const r::GlesStats after = r::gles_stats(*dev);
        std::printf("    %s: %llu of 4 from binaries\n", class_name(cls), static_cast<unsigned long long>(after.programs_from_binary - before.programs_from_binary));
        JAGE_CHECK(after.programs_from_binary - before.programs_from_binary == 4 && after.programs_linked == before.programs_linked);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// The start replay names every shader "listed": the slowest line calls each stage by its name and entry, as the pipeline list's object records do.
JAGE_TEST(gles, the_slowest_line_names_each_stage_by_name_and_entry) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        const RhiLines info(jage::core::Severity::Info);
        {
            std::unique_ptr<r::Device> dev = make_device(cls);
            if (dev == nullptr) return;
            const auto listed = [&](r::ShaderStage stage, std::string_view text, std::span<const r::ShaderBinding> bindings, std::string_view entry) {
                r::ShaderDesc sd;
                sd.stage = stage;
                sd.code = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
                sd.bindings = bindings;
                sd.entry = entry;
                sd.name = "listed";
                return dev->create_shader(sd);
            };
            const auto vs = listed(r::ShaderStage::Vertex, kFullVs, {}, "vsMain");
            const auto fs = listed(r::ShaderStage::Fragment, kSlotsFs, kSlotsBindings, "fsMain");
            const r::PipelineHandle p = slots_pipeline(*dev, *vs, *fs);
            JAGE_CHECK(p.valid());
            dev->destroy(p);
        }
        JAGE_CHECK(info.count("gles links slowest: listed vsMain + listed fsMain: text ") == 1);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A driver keeps state past eglTerminate: unloading EGL with each device would leak it once per device.
JAGE_TEST(gles, the_egl_library_stays_loaded_after_the_last_device) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        dev.reset();
#if defined(__ANDROID__)
        void* egl = dlopen("libEGL.so", RTLD_NOW | RTLD_NOLOAD);
#else
        void* egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_NOLOAD);
#endif
        std::printf("    %s: EGL %s after the device\n", class_name(cls), egl != nullptr ? "still loaded" : "unloaded");
        JAGE_CHECK(egl != nullptr);
        if (egl != nullptr) dlclose(egl);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// The clears of one frame run as one batch ahead of the list submitted after them, also while another thread submits beside the caller.
JAGE_TEST(gles, clears_at_creation_run_as_one_batch_ahead_of_the_submit_after_them) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        constexpr std::size_t kCount = 48;
        constexpr std::uint32_t kSize = 8;
        r::TextureDesc td;
        td.width = td.height = kSize;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        td.name = "gles-cleared";
        // a second thread waits for the idle device all the while: each wait posts the batch it finds
        std::atomic<bool> stop{false};
        std::thread beside([&] { while (!stop.load(std::memory_order_acquire)) dev->wait_idle(); });
        const r::UploadStats u0 = dev->upload_stats();
        std::vector<r::TextureHandle> made(kCount);
        std::vector<r::CommandList*> fills(kCount);
        std::uint64_t last = 0;
        for (std::size_t i = 0; i < kCount; ++i) {
            made[i] = dev->create_texture(td);
            // white over the whole texture, recorded before the clear is asked for and submitted right after it
            fills[i] = dev->create_command_list(r::QueueType::Graphics, "gles-fill");
            fills[i]->begin();
            r::RenderPassDesc rp = pass_into(made[i], 0, "gles-fill");
            for (float& c : rp.colors[0].clear) c = 1.0f;
            fills[i]->begin_render_pass(rp);
            fills[i]->end_render_pass();
            fills[i]->end();
            JAGE_CHECK(dev->clear_at_creation(made[i], r::ResourceState::RenderTarget));
            r::CommandList* lists[] = {fills[i]};
            last = dev->submit(r::QueueType::Graphics, lists);
        }
        stop.store(true, std::memory_order_release);
        beside.join();
        dev->wait(r::QueueType::Graphics, last);
        const r::UploadStats u1 = dev->upload_stats();
        JAGE_CHECK(u1.clears_at_creation - u0.clears_at_creation == kCount && u1.batches - u0.batches >= 1 && u1.batches - u0.batches <= kCount);
        // every texture holds its fill: no clear ran behind the list submitted after it
        const std::uint32_t pitch = r::texture_copy_pitch(kSize * 4);
        r::BufferDesc bd;
        bd.size = std::uint64_t{pitch} * kSize;
        bd.memory = r::MemoryKind::Readback;
        bd.usage = r::BufferUsage::CopyDest;
        bd.name = "gles-cleared-readback";
        const r::BufferHandle readback = dev->create_buffer(bd);
        std::size_t filled = 0;
        for (std::size_t i = 0; i < kCount; ++i) {
            run(*dev, [&](r::CommandList& cl) {
                const r::TextureBarrier tb{made[i], r::ResourceState::RenderTarget, r::ResourceState::CopySource};
                cl.barrier({&tb, 1}, {});
                cl.copy_texture_to_buffer(made[i], r::TextureRegion{}, readback, 0, pitch);
            });
            const auto* px = static_cast<const std::uint8_t*>(dev->map(readback));
            if (px != nullptr && near(px + std::size_t{kSize / 2} * pitch + std::size_t{kSize / 2} * 4, 255, 255, 255, 255)) ++filled;
            else if (px != nullptr) print_px("a texture cleared behind its fill", px);
            dev->unmap(readback);
        }
        std::printf("    %s: %zu of %zu textures hold the fill submitted after their clear, %llu batches\n", class_name(cls), filled, kCount, static_cast<unsigned long long>(u1.batches - u0.batches));
        JAGE_CHECK(filled == kCount);
        // a batch of its own: three clears wait for one submit and read zero
        r::TextureHandle zero[3];
        const r::UploadStats b0 = dev->upload_stats();
        for (r::TextureHandle& t : zero) { t = dev->create_texture(td); JAGE_CHECK(dev->clear_at_creation(t, r::ResourceState::RenderTarget)); }
        JAGE_CHECK(dev->upload_stats().batches == b0.batches);
        run(*dev, [&](r::CommandList& cl) {
            const r::TextureBarrier tb{zero[2], r::ResourceState::RenderTarget, r::ResourceState::CopySource};
            cl.barrier({&tb, 1}, {});
            cl.copy_texture_to_buffer(zero[2], r::TextureRegion{}, readback, 0, pitch);
        });
        const r::UploadStats b1 = dev->upload_stats();
        JAGE_CHECK(b1.batches - b0.batches == 1 && b1.clears_at_creation - b0.clears_at_creation == 3);
        if (const auto* px = static_cast<const std::uint8_t*>(dev->map(readback)); px != nullptr) JAGE_CHECK(near(px, 0, 0, 0, 0, 0));
        dev->unmap(readback);
        dev->wait_idle();
        for (const r::TextureHandle t : zero) dev->destroy(t);
        for (std::size_t i = 0; i < kCount; ++i) { dev->destroy_command_list(fills[i]); dev->destroy(made[i]); }
        dev->destroy(readback);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

#if defined(JAGE_RHI_GLES)
namespace {

// `ladder` with its version line replaced by the indexed form's stored head.
std::string indexed_text(std::string_view ladder) { return std::string(jage::shaders::kIndexedHead310) + std::string(ladder.substr(ladder.find('\n') + 1)); }

constexpr char kRedFs[] = R"(#version 300 es
precision highp float;
layout(location = 0) out highp vec4 o;
void main() { o = vec4(1.0, 0.0, 0.0, 1.0); }
)";

// The first of `lines` that starts with `prefix`, empty when none does.
std::string first_line(const RhiLines& lines, std::string_view prefix) {
    const std::lock_guard lock(lines.mutex);
    for (const std::string& l : lines.lines)
        if (l.starts_with(prefix)) return l;
    return {};
}

// Every reader of the slots contract in both stages: a 2D texture by Sample, SampleLevel, Load and size, a cube, an array, a 3D texture,
// ordinal 0, a window texture and a record of 28 texels; one RGBA32UI texel a read.
constexpr char kEveryReadSource[] = R"(#define JAGE_SLOTS_2D 10
#define JAGE_SLOTS_CUBE 1
#define JAGE_SLOTS_ARRAY 1
#define JAGE_SLOTS_3D 1
import bindless;
import bindless_array;
import bindless_volume;
import records;
#include "bindless_ops.slang"
struct Rec { uint4 words[28]; };
[vk::binding(0, 2)] StructuredBuffer<Rec> gRecsA;
[vk::binding(1, 2)] StructuredBuffer<Rec> gRecsB;
struct Push { uint4 h; uint4 g; };
ConstantBuffer<Push> gPush;
Rec rec(uint slot, uint index) {
#if JAGE_RECORD_TEXTURES
    return record_at<Rec, 28>(slot, index);
#else
    return slot == 0u ? gRecsA[index] : gRecsB[index];
#endif
}
uint4 bytes(float4 c) { return uint4(round(saturate(c) * 255.0)); }
struct VOut { float4 position : SV_Position; nointerpolation uint4 tex : TEXCOORD0; nointerpolation uint4 word : TEXCOORD1; };
[shader("vertex")]
VOut vsEveryRead(uint id : SV_VertexID) {
    VOut o;
    const float2 p = float2(float((id << 1u) & 2u), float(id & 2u));
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.tex = bytes(sample_bindless_level(gPush.h.x, 0u, float2(0.25, 0.5), 0.0));
    o.word = rec(1u, gPush.g.w).words[27];
    return o;
}
[shader("fragment")]
uint4 fsEveryRead(VOut v) : SV_Target {
    const uint x = uint(v.position.x);
    const float2 uv = float2(0.25, 0.5);
    if (x == 0u) return bytes(sample_bindless(gPush.h.x, 0u, uv));
    if (x == 1u) return bytes(sample_bindless_level(gPush.h.x, 0u, uv, 0.0));
    if (x == 2u) return bytes(bindless_load(gPush.h.x, int3(1, 0, 0)));
    if (x == 3u) { uint w = 0u, h = 0u; bindless_size(gPush.h.x, w, h); return uint4(w, h, 0u, 1u); }
    if (x == 4u) return bytes(bindless_cube_sample(gPush.h.y, 0u, float3(1.0, 0.0, 0.0)));
    if (x == 5u) return bytes(sample_bindless_array(gPush.h.z, 0u, uv, 1.0));
    if (x == 6u) return bytes(sample_bindless_3d(gPush.h.w, 0u, float3(0.5, 0.5, 0.5)));
    if (x == 7u) return bytes(sample_bindless(gPush.g.x, 0u, uv));
    if (x == 8u) return bytes(sample_bindless(gPush.g.y, 0u, uv));
    if (x < 37u) return rec(0u, gPush.g.z).words[x - 9u];
    if (x == 37u) return v.tex;
    return v.word;
}
)";
constexpr std::uint32_t kEveryReadTexels = 39, kRecordWords = 28, kOwnRecord = 2, kPackedRecord = 1;

// One read a fragment entry over the textures and records of kEveryReadSource, each entry a program of its own.
constexpr char kReadAloneSource[] = R"(#define JAGE_SLOTS_2D 10
#define JAGE_SLOTS_CUBE 1
#define JAGE_SLOTS_ARRAY 1
#define JAGE_SLOTS_3D 1
import bindless;
import bindless_array;
import bindless_volume;
import records;
#include "bindless_ops.slang"
struct Rec { uint4 words[28]; };
[vk::binding(0, 2)] StructuredBuffer<Rec> gRecsA;
[vk::binding(1, 2)] StructuredBuffer<Rec> gRecsB;
struct Push { uint4 h; uint4 g; };
ConstantBuffer<Push> gPush;
Rec rec(uint slot, uint index) {
#if JAGE_RECORD_TEXTURES
    return record_at<Rec, 28>(slot, index);
#else
    return slot == 0u ? gRecsA[index] : gRecsB[index];
#endif
}
uint4 bytes(float4 c) { return uint4(round(saturate(c) * 255.0)); }
[shader("vertex")]
float4 vsAlone(uint id : SV_VertexID) : SV_Position {
    const float2 p = float2(float((id << 1u) & 2u), float(id & 2u));
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}
[shader("fragment")] uint4 fsTexture() : SV_Target { return bytes(bindless_sample(gPush.h.x, 0u, float2(0.25, 0.5))); }
[shader("fragment")] uint4 fsTextureLod() : SV_Target { return bytes(bindless_sample_level(gPush.h.x, 0u, float2(0.25, 0.5), 0.0)); }
[shader("fragment")] uint4 fsTextureGrad() : SV_Target { return bytes(bindless_sample_grad(gPush.h.x, 0u, float2(0.25, 0.5), float2(0.0, 0.0), float2(0.0, 0.0))); }
[shader("fragment")] uint4 fsTextureBias() : SV_Target { return bytes(bindless_sample_bias(gPush.h.x, 0u, float2(0.25, 0.5), 0.0)); }
[shader("fragment")] uint4 fsTextureSize() : SV_Target { uint w = 0u, h = 0u; bindless_size(gPush.h.x, w, h); return uint4(w, h, 0u, 1u); }
[shader("fragment")] uint4 fsWindow() : SV_Target { return bytes(bindless_sample(gPush.g.y, 0u, float2(0.25, 0.5))); }
[shader("fragment")] uint4 fsCube() : SV_Target { return bytes(bindless_cube_sample(gPush.h.y, 0u, float3(1.0, 0.0, 0.0))); }
[shader("fragment")] uint4 fsCubeLod() : SV_Target { return bytes(bindless_cube_sample_level(gPush.h.y, 0u, float3(1.0, 0.0, 0.0), 0.0)); }
[shader("fragment")] uint4 fsArray() : SV_Target { return bytes(bindless_array_sample(gPush.h.z, 0u, float3(0.25, 0.5, 1.0))); }
[shader("fragment")] uint4 fsArrayLod() : SV_Target { return bytes(bindless_array_sample_level(gPush.h.z, 0u, float3(0.25, 0.5, 1.0), 0.0)); }
[shader("fragment")] uint4 fsVolume() : SV_Target { return bytes(bindless_3d_sample(gPush.h.w, 0u, float3(0.5, 0.5, 0.5))); }
[shader("fragment")] uint4 fsVolumeLod() : SV_Target { return bytes(bindless_3d_sample_level(gPush.h.w, 0u, float3(0.5, 0.5, 0.5), 0.0)); }
[shader("fragment")] uint4 fsRecordOwn() : SV_Target { return rec(0u, gPush.g.z).words[5]; }
[shader("fragment")] uint4 fsRecordPacked() : SV_Target { return rec(1u, gPush.g.w).words[27]; }
[shader("fragment")] uint4 fsFetch() : SV_Target { return bytes(bindless_load(gPush.h.x, int3(1, 0, 0))); }
[shader("fragment")] uint4 fsGather() : SV_Target { return bytes(bindless_gather_red(gPush.h.x, 0u, float2(0.25, 0.5))); }
)";

r::TextureHandle every_read_texture(r::Device& dev, r::TextureType type, std::uint32_t w, std::uint32_t depth, std::uint32_t layers, std::span<const std::uint8_t> rgba,
                                    r::BindlessResidency residency, std::string_view name) {
    r::TextureDesc td;
    td.type = type;
    td.width = w;
    td.depth = depth;
    td.layers = layers;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    td.residency = residency;
    td.name = name;
    return dev.create_texture(td, rgba);
}

// The record words of two buffers: 4 records of 28 texels each.
std::vector<std::uint32_t> record_words(std::uint32_t seed) {
    std::vector<std::uint32_t> words(std::size_t{4} * kRecordWords * 4);
    for (std::uint32_t& w : words) { seed = seed * 1664525u + 1013904223u; w = seed; }
    return words;
}

// What every read of kEveryReadSource returns, from the bytes the textures and records were made with.
std::vector<std::uint32_t> every_read_expected(const std::vector<std::uint32_t>& own, const std::vector<std::uint32_t>& packed) {
    std::vector<std::uint32_t> out;
    const auto px = [&](std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) { out.insert(out.end(), {a, b, c, d}); };
    px(10, 20, 30, 255);
    px(10, 20, 30, 255);
    px(200, 100, 50, 255);
    px(2, 1, 0, 1);
    px(40, 80, 120, 255);
    px(90, 60, 30, 255);
    px(70, 140, 210, 255);
    px(255, 255, 255, 255);
    px(250, 5, 128, 255);
    for (std::uint32_t k = 0; k < kRecordWords; ++k) out.insert(out.end(), own.begin() + (kOwnRecord * kRecordWords + k) * 4, own.begin() + (kOwnRecord * kRecordWords + k) * 4 + 4);
    px(10, 20, 30, 255);
    const std::size_t last = (kPackedRecord * kRecordWords + kRecordWords - 1) * 4;
    out.insert(out.end(), packed.begin() + static_cast<std::ptrdiff_t>(last), packed.begin() + static_cast<std::ptrdiff_t>(last + 4));
    return out;
}

// The textures, the window alias and the record buffers the every-read cases read, made once a device so that every draw sees one window entry.
struct ReadResources {
    r::TextureHandle t2d, tcube, tarray, t3d, twindow;
    r::BufferHandle own, packed;
    std::uint32_t alias = r::kInvalidBindless;
};

ReadResources make_read_resources(r::Device& dev, const std::vector<std::uint32_t>& own, const std::vector<std::uint32_t>& packed) {
    const std::uint8_t flat[] = {10, 20, 30, 255, 200, 100, 50, 255};
    std::uint8_t cube[24];
    for (int i = 0; i < 6; ++i) { cube[i * 4] = 40; cube[i * 4 + 1] = 80; cube[i * 4 + 2] = 120; cube[i * 4 + 3] = 255; }
    const std::uint8_t layers[] = {1, 2, 3, 255, 90, 60, 30, 255};
    const std::uint8_t volume[] = {70, 140, 210, 255};
    const std::uint8_t window[] = {250, 5, 128, 255};
    ReadResources res;
    res.t2d = every_read_texture(dev, r::TextureType::Texture2D, 2, 1, 1, flat, r::BindlessResidency::Global, "every-read-2d");
    res.tcube = every_read_texture(dev, r::TextureType::TextureCube, 1, 1, 1, cube, r::BindlessResidency::Global, "every-read-cube");
    res.tarray = every_read_texture(dev, r::TextureType::Texture2DArray, 1, 1, 2, layers, r::BindlessResidency::Global, "every-read-array");
    res.t3d = every_read_texture(dev, r::TextureType::Texture3D, 1, 1, 1, volume, r::BindlessResidency::Global, "every-read-3d");
    res.twindow = every_read_texture(dev, r::TextureType::Texture2D, 1, 1, 1, window, r::BindlessResidency::Window, "every-read-window");
    res.alias = dev.bindless_alias(dev.bindless_index(res.twindow), 3);
    r::BufferDesc bd;
    bd.usage = r::BufferUsage::Storage;
    bd.size = own.size() * 4;
    bd.name = "every-read-own";
    res.own = dev.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(own.data()), bd.size));
    bd.size = packed.size() * 4;
    bd.name = "every-read-packed";
    res.packed = dev.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(packed.data()), bd.size));
    return res;
}

void destroy_read_resources(r::Device& dev, const ReadResources& res) {
    for (const r::TextureHandle t : {res.t2d, res.tcube, res.tarray, res.t3d, res.twindow}) dev.destroy(t);
    for (const r::BufferHandle b : {res.own, res.packed}) dev.destroy(b);
}

// Entries `vs_entry` and `fs_entry` of `source` compiled for the device's target and drawn over `res` in a submit and pass of their own into
// `texels` texels; empty when a stage does not compile or the pipeline does not link.
std::vector<std::uint32_t> draw_reads(r::Device& dev, const ReadResources& res, const std::string& source, const char* vs_entry, const char* fs_entry, std::uint32_t texels) {
    const jage::shaders::Target target = r::shader_target(dev);
    std::vector<r::ShaderBinding> vb, fb;
    auto vs = r::testing::flat_shader(dev, target, vs_entry, r::ShaderStage::Vertex, vb, nullptr, source);
    auto fs = r::testing::flat_shader(dev, target, fs_entry, r::ShaderStage::Fragment, fb, nullptr, source);
    if (vs == nullptr || fs == nullptr) return {};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.fragment = fs.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_formats[0] = r::Format::RGBA32Uint;
    pd.name = "every-read";
    const r::PipelineHandle p = dev.create_graphics_pipeline(pd);
    if (!p.valid()) return {};
    r::TextureDesc td;
    td.width = texels;
    td.format = r::Format::RGBA32Uint;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "every-read-target";
    const r::TextureHandle color = dev.create_texture(td);
    r::BufferDesc rd;
    rd.size = r::texture_copy_pitch(texels * 16);
    rd.memory = r::MemoryKind::Readback;
    rd.usage = r::BufferUsage::CopyDest;
    rd.name = "every-read-readback";
    const r::BufferHandle readback = dev.create_buffer(rd);
    const r::TextureHandle globals[] = {res.t2d, res.tcube, res.tarray, res.t3d};
    run(dev, [&](r::CommandList& cl) {
        readable(cl, {res.t2d, res.tcube, res.tarray, res.t3d, res.twindow});
        cl.use_resources(globals, {});
        const r::TextureBarrier to_target{color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
        cl.barrier({&to_target, 1}, {});
        cl.begin_render_pass(pass_into(color));
        cl.set_pipeline(p);
        cl.set_bindless_window(3, 0);
        cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 0, res.own, 0);
        cl.set_parameter_buffer(r::BindingKind::StorageBuffer, 1, res.packed, 0);
        push(cl, {dev.bindless_index(res.t2d), dev.bindless_index(res.tcube), dev.bindless_index(res.tarray), dev.bindless_index(res.t3d), r::kInvalidBindless, res.alias, kOwnRecord, kPackedRecord});
        cl.draw(3, 1, 0, 0);
        cl.end_render_pass();
        const r::TextureBarrier to_copy{color, r::ResourceState::RenderTarget, r::ResourceState::CopySource};
        cl.barrier({&to_copy, 1}, {});
        cl.copy_texture_to_buffer(color, r::TextureRegion{}, readback, 0, static_cast<std::uint32_t>(rd.size));
    });
    std::vector<std::uint32_t> out(std::size_t{texels} * 4);
    std::memcpy(out.data(), dev.map(readback), out.size() * 4);
    dev.destroy(color);
    dev.destroy(readback);
    dev.destroy(p);
    return out;
}

// kEveryReadSource drawn once: the 39 texels, empty when a stage does not compile or the pipeline does not link.
std::vector<std::uint32_t> draw_every_read(r::Device& dev, const std::string& source, const std::vector<std::uint32_t>& own, const std::vector<std::uint32_t>& packed) {
    const ReadResources res = make_read_resources(dev, own, packed);
    std::vector<std::uint32_t> out = draw_reads(dev, res, source, "vsEveryRead", "fsEveryRead", kEveryReadTexels);
    destroy_read_resources(dev, res);
    return out;
}

// The first texel of `got` that differs from `want`, printed; true when they are equal.
bool same_texels(const char* what, const std::vector<std::uint32_t>& got, const std::vector<std::uint32_t>& want) {
    if (got == want) return true;
    std::size_t i = 0;
    while (i < got.size() && i < want.size() && got[i] == want[i]) ++i;
    if (i >= got.size() || i >= want.size()) std::printf("    %s: %zu values, %zu wanted\n", what, got.size(), want.size());
    else std::printf("    %s: texel %zu component %zu is %u, %u wanted\n", what, i / 4, i % 4, got[i], want[i]);
    return false;
}

// The capture program of vertex_capture_stores_named_outputs on `dev`, its text `vs_text`: true when the four captured vertices are the CPU's.
bool captures_the_named_outputs(r::Device& dev, std::string_view vs_text) {
    const r::ShaderBinding vs_bindings[] = {{"JagePush", r::BindingKind::PushConstants, g::kParameterSet, 0, 16, false}};
    auto vs = shader(dev, r::ShaderStage::Vertex, vs_text, vs_bindings, "capture-vs");
    if (vs == nullptr) return false;
    const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
    const r::VertexBufferLayout layouts[] = {{12, false, false}};
    const std::string_view outputs[] = {"jage_capture_pos", "jage_capture_w"};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.capture_outputs = outputs;
    pd.name = "capture";
    const r::PipelineHandle p = dev.create_graphics_pipeline(pd);
    if (!p.valid()) return false;
    float positions[15];
    for (int i = 0; i < 15; ++i) positions[i] = static_cast<float>(i);
    r::BufferDesc in;
    in.size = sizeof positions;
    in.usage = r::BufferUsage::Vertex;
    in.name = "capture-in";
    const r::BufferHandle vb = dev.create_buffer(in, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(positions), sizeof positions));
    r::BufferDesc out;
    out.size = 4 * 16;
    out.usage = r::BufferUsage::Vertex | r::BufferUsage::CopySource;
    out.name = "capture-out";
    const r::BufferHandle ob = dev.create_buffer(out);
    r::BufferDesc rb;
    rb.size = out.size;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle readback = dev.create_buffer(rb);
    bool recorded = false;
    run(dev, [&](r::CommandList& cl) {
        const float offset[4] = {0.5f, 0.25f, 0.125f, 0.0f};
        cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(offset), sizeof offset));
        recorded = cl.capture_vertices(p, {&vb, 1}, ob, 0, 1, 4);
        const r::BufferBarrier bb{ob, r::ResourceState::Common, r::ResourceState::CopySource};
        cl.barrier({}, {&bb, 1});
        cl.copy_buffer(ob, 0, readback, 0, out.size);
    });
    const auto* got = static_cast<const float*>(dev.map(readback));
    bool ok = recorded;
    for (int v = 0; v < 4; ++v) {
        const int src = v + 1;
        const float want[4] = {positions[src * 3] * 2 + 0.5f, positions[src * 3 + 1] * 2 + 0.25f, positions[src * 3 + 2] * 2 + 0.125f, static_cast<float>(src)};
        for (int c = 0; c < 4; ++c) ok = ok && got[v * 4 + c] == want[c];
    }
    if (!ok) std::printf("    captured %g %g %g %g ...\n", static_cast<double>(got[0]), static_cast<double>(got[1]), static_cast<double>(got[2]), static_cast<double>(got[3]));
    for (const r::BufferHandle b : {vb, ob, readback}) dev.destroy(b);
    dev.destroy(p);
    return ok;
}

// The driver lists GL_EXT_gpu_shader5 and reports 3.2: JAGE_GLES_INDEXED_HEAD=310 gives it the stored head.
bool stored_head_reachable(const r::Device& dev) { return dev.facts().gpu_shader5 && r::gles_stats(dev).version_minor >= 2; }

// A gl32 device made under JAGE_GLES_INDEXED_HEAD=310, the switch taken away again before the device is used.
std::unique_ptr<r::Device> make_stored_head_device(std::string_view cache, std::string* start_line) {
    JAGE_CHECK(jage::platform::set_env("JAGE_GLES_INDEXED_HEAD", "310"));
    std::unique_ptr<r::Device> dev;
    {
        RhiLines lines(jage::core::Severity::Info);
        dev = make_device(r::DeviceClass::Gl32, cache);
        if (start_line != nullptr) *start_line = first_line(lines, "gles: ");
    }
    JAGE_CHECK(jage::platform::unset_env("JAGE_GLES_INDEXED_HEAD"));
    return dev;
}

}  // namespace
#endif

// The indexed form and the ladder form of one entry draw the same bytes: every reader of the slots contract in both stages, on gl32 and gl31.
JAGE_TEST(gles, the_indexed_form_draws_the_bytes_of_the_ladder_form) {
#if defined(JAGE_RHI_GLES)
    const jage::test::TempDir tmp("gles-every-read");
    const std::string source = jage::platform::join(tmp.path(), "every_read.slang");
    JAGE_CHECK(jage::platform::write_text(source, kEveryReadSource));
    const std::vector<std::uint32_t> own = record_words(0x2545F491u), packed = record_words(0x9E3779B9u);
    const std::vector<std::uint32_t> want = every_read_expected(own, packed);
    std::vector<std::uint32_t> drawn[2];
    const r::DeviceClass classes[] = {r::DeviceClass::Gl32, r::DeviceClass::Gl31};
    for (int i = 0; i < 2; ++i) {
        std::unique_ptr<r::Device> dev = make_device(classes[i]);
        if (dev == nullptr) return;
        JAGE_CHECK(dev->capabilities().shader_code == (i == 0 ? r::ShaderCode::GlslEsIndexed : r::ShaderCode::GlslEs));
        drawn[i] = draw_every_read(*dev, source, own, packed);
        JAGE_CHECK(!drawn[i].empty());
        JAGE_CHECK(same_texels(r::device_class_name(classes[i]).data(), drawn[i], want));
    }
    JAGE_CHECK(same_texels("gl32 against gl31", drawn[0], drawn[1]));
    std::printf("    gl32 and gl31: %u texels of every read equal to each other and to the CPU's\n", kEveryReadTexels);
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// Each indexed read alone is a program of its own on gl32 and draws the CPU's texel (manual 07, "The indexed form").
JAGE_TEST(gles, each_indexed_read_draws_alone_on_gl32) {
#if defined(JAGE_RHI_GLES)
    const jage::test::TempDir tmp("gles-read-alone");
    const std::string source = jage::platform::join(tmp.path(), "read_alone.slang");
    JAGE_CHECK(jage::platform::write_text(source, kReadAloneSource));
    const std::vector<std::uint32_t> own = record_words(0x2545F491u), packed = record_words(0x9E3779B9u);
    const auto words = [](const std::vector<std::uint32_t>& w, std::uint32_t record, std::uint32_t word) {
        const std::size_t at = (std::size_t{record} * kRecordWords + word) * 4;
        return std::array<std::uint32_t, 4>{w[at], w[at + 1], w[at + 2], w[at + 3]};
    };
    struct Read { const char* entry; const char* construct; std::array<std::uint32_t, 4> want; };
    const Read reads[] = {{"fsTexture", "texture on sampler2D[]", {10, 20, 30, 255}},
                          {"fsTextureLod", "textureLod on sampler2D[]", {10, 20, 30, 255}},
                          {"fsTextureGrad", "textureGrad on sampler2D[]", {10, 20, 30, 255}},
                          {"fsTextureBias", "texture with bias on sampler2D[]", {10, 20, 30, 255}},
                          {"fsTextureSize", "textureSize on sampler2D[]", {2, 1, 0, 1}},
                          {"fsWindow", "texture on sampler2D[] through a window entry", {250, 5, 128, 255}},
                          {"fsCube", "texture on samplerCube[]", {40, 80, 120, 255}},
                          {"fsCubeLod", "textureLod on samplerCube[]", {40, 80, 120, 255}},
                          {"fsArray", "texture on sampler2DArray[]", {90, 60, 30, 255}},
                          {"fsArrayLod", "textureLod on sampler2DArray[]", {90, 60, 30, 255}},
                          {"fsVolume", "texture on sampler3D[]", {70, 140, 210, 255}},
                          {"fsVolumeLod", "textureLod on sampler3D[]", {70, 140, 210, 255}},
                          {"fsRecordOwn", "texelFetch on the record usampler2D[]", words(own, kOwnRecord, 5)},
                          {"fsRecordPacked", "texelFetch on the record usampler2D[]", words(packed, kPackedRecord, kRecordWords - 1)},
                          {"fsFetch", "texelFetch on sampler2D[]", {200, 100, 50, 255}},
                          {"fsGather", "gather as four fetches on sampler2D[]", {10, 200, 200, 10}}};
    std::unique_ptr<r::Device> dev = make_device(r::DeviceClass::Gl32);
    if (dev == nullptr) return;
    JAGE_CHECK(dev->capabilities().shader_code == r::ShaderCode::GlslEsIndexed);
    const ReadResources res = make_read_resources(*dev, own, packed);
    std::size_t equal = 0;
    for (const Read& read : reads) {
        // a driver that fails inside its compiler ends the process: the line before it names the read
        std::printf("    %s (%s): ", read.entry, read.construct);
        std::fflush(stdout);
        const std::vector<std::uint32_t> got = draw_reads(*dev, res, source, "vsAlone", read.entry, 1);
        const std::vector<std::uint32_t> want(read.want.begin(), read.want.end());
        const bool same = got == want;
        if (same) std::printf("the CPU's texel\n");
        else if (got.size() != 4) std::printf("%zu values\n", got.size());
        else std::printf("%u %u %u %u, %u %u %u %u wanted\n", got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
        JAGE_CHECK(same);
        equal += same ? 1 : 0;
    }
    destroy_read_resources(*dev, res);
    std::printf("    gl32: %zu of %zu reads alone draw the CPU's texel\n", equal, std::size(reads));
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A device without a class takes gl32 where the driver compiles the probe and no list row caps it; gl31 and gl30 keep the ladder form and the facts.
JAGE_TEST(gles, a_gl32_device_names_its_class_code_and_head) {
#if defined(JAGE_RHI_GLES)
    std::unique_ptr<r::Device> dev;
    std::string line;
    {
        RhiLines lines(jage::core::Severity::Info);
        dev = make_device(r::DeviceClass::None);
        line = first_line(lines, "gles: ");
    }
    if (dev == nullptr) return;
    std::printf("    %s\n", line.c_str());
    const r::DeviceFacts facts = dev->facts();
    if (jage::test::gles_class_capped(r::DeviceClass::Gl32, "a device without a class taking gl32", &facts)) return;
    const bool es32 = r::gles_stats(*dev).version_minor >= 2;
    JAGE_CHECK(dev->capabilities().device_class == r::DeviceClass::Gl32 && dev->capabilities().shader_code == r::ShaderCode::GlslEsIndexed && facts.indexed_samplers);
    JAGE_CHECK(line.find(es32 ? "; indexed sampler arrays compiled as #version 320 es, " : "; indexed sampler arrays compiled as #version 310 es with the extension, ") != std::string::npos);
    JAGE_CHECK(line.find(facts.gpu_shader5 ? "GL_EXT_gpu_shader5 yes" : "GL_EXT_gpu_shader5 no") != std::string::npos);
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> other = make_device(cls);
        JAGE_CHECK(other != nullptr);
        if (other == nullptr) return;
        JAGE_CHECK(other->capabilities().device_class == cls && other->capabilities().shader_code == r::ShaderCode::GlslEs);
        JAGE_CHECK(other->facts().gpu_shader5 == facts.gpu_shader5 && other->facts().indexed_samplers == facts.indexed_samplers);
    }
    if (!stored_head_reachable(*dev)) {
        std::printf("    the driver does not list GL_EXT_gpu_shader5: the stored head 310 is not reached here, the 320 head is checked alone\n");
        return;
    }
    std::string stored_line;
    std::unique_ptr<r::Device> stored = make_stored_head_device({}, &stored_line);
    JAGE_CHECK(stored != nullptr);
    if (stored == nullptr) return;
    std::printf("    %s\n", stored_line.c_str());
    JAGE_CHECK(stored_line.find("; indexed sampler arrays compiled as #version 310 es with the extension, ") != std::string::npos);
    const jage::test::TempDir tmp("gles-every-read-310");
    const std::string source = jage::platform::join(tmp.path(), "every_read.slang");
    JAGE_CHECK(jage::platform::write_text(source, kEveryReadSource));
    const std::vector<std::uint32_t> own = record_words(0x2545F491u), packed = record_words(0x9E3779B9u);
    const std::vector<std::uint32_t> head310 = draw_every_read(*stored, source, own, packed), head320 = draw_every_read(*dev, source, own, packed);
    JAGE_CHECK(!head310.empty() && same_texels("head 310 against head 320", head310, head320));
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A driver the engine's driver list caps below gl32 (llvmpipe): a device without a class takes gl31 and the ladder form and its start line names
// the row; a device named gl32 is refused with the row (manual 08, "Driver list"). JAGE_GLES_IGNORE_CLASS_CAP=1 lets the named gl32 through.
JAGE_TEST(gles, a_capped_driver_takes_gl31_and_refuses_a_named_gl32) {
#if defined(JAGE_RHI_GLES)
    std::unique_ptr<r::Device> dev;
    std::string line;
    {
        RhiLines lines(jage::core::Severity::Info);
        dev = make_device(r::DeviceClass::None);
        line = first_line(lines, "gles: ");
    }
    if (dev == nullptr) return;
    std::printf("    %s\n", line.c_str());
    const r::DeviceFacts facts = dev->facts();
    std::string row;
    const r::DeviceClass cap = r::gles_class_cap(facts, &row);
    if (cap == r::DeviceClass::None) {
        std::printf("    the driver list caps %s nowhere: not checked on this driver\n", dev->capabilities().device_name.c_str());
        return;
    }
    JAGE_CHECK(cap == r::DeviceClass::Gl31 && row.find("lp_bld_sample_soa.c") != std::string::npos);
    JAGE_CHECK(dev->capabilities().device_class == r::DeviceClass::Gl31 && dev->capabilities().shader_code == r::ShaderCode::GlslEs && facts.indexed_samplers);
    JAGE_CHECK(line.find("; indexed sampler arrays capped at gl31 by the driver list (" + row + "); the probe compiled as ") != std::string::npos);
    dev.reset();
    r::DeviceDesc dd;
    dd.backend = r::Backend::Gles;
    dd.prefer_native = false;
    dd.device_class = r::DeviceClass::Gl32;
    std::string refusal, lift;
    std::unique_ptr<r::Device> named;
    {
        RhiLines warnings(jage::core::Severity::Warning);
        named = r::create_device(dd);
        refusal = first_line(warnings, "no OpenGL ES device: ");
    }
    if (jage::platform::get_fault_switch("JAGE_GLES_IGNORE_CLASS_CAP", lift) && lift == "1") {
        std::printf("    JAGE_GLES_IGNORE_CLASS_CAP=1: the named gl32 is let through\n");
        JAGE_CHECK(named != nullptr && named->capabilities().device_class == r::DeviceClass::Gl32);
        return;
    }
    std::printf("    %s\n", refusal.c_str());
    JAGE_CHECK(named == nullptr && refusal == "no OpenGL ES device: the class gl32 is capped at gl31 for this driver by the driver list (" + row + ")");
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// create_shader refuses a text of the other form; a program binary is found only by the class and the head that linked it.
JAGE_TEST(gles, a_text_of_the_other_form_is_refused_and_a_binary_of_another_class_or_head_is_not_found) {
#if defined(JAGE_RHI_GLES)
    const std::string indexed_vs = indexed_text(kFullVs), indexed_fs = indexed_text(kRedFs);
    {
        std::unique_ptr<r::Device> gl31 = make_device(r::DeviceClass::Gl31);
        if (gl31 == nullptr) return;
        std::unique_ptr<r::Device> gl32 = make_device(r::DeviceClass::Gl32);
        if (gl32 == nullptr) return;
        RhiErrors errors;
        JAGE_CHECK(shader(*gl31, r::ShaderStage::Vertex, indexed_vs, {}, "indexed-vs") == nullptr);
        JAGE_CHECK(shader(*gl32, r::ShaderStage::Vertex, kFullVs, {}, "ladder-vs") == nullptr);
        std::printf("    %s", errors.text.c_str());
        JAGE_CHECK(errors.has("create_shader indexed-vs: the code is the indexed GLSL ES form and the class gl31 takes the other"));
        JAGE_CHECK(errors.has("create_shader ladder-vs: the code is the ladder GLSL ES form and the class gl32 takes the other"));
    }
    const jage::test::TempDir dir("gles-binaries-by-class");
    bool binaries = true;
    const auto link = [&](std::unique_ptr<r::Device> dev, bool indexed) {
        r::GlesStats st;
        if (dev == nullptr) return st;
        binaries = binaries && dev->capabilities().program_binaries;
        const auto vs = shader(*dev, r::ShaderStage::Vertex, indexed ? std::string_view(indexed_vs) : std::string_view(kFullVs), {}, "full-vs");
        const auto fs = shader(*dev, r::ShaderStage::Fragment, indexed ? std::string_view(indexed_fs) : std::string_view(kRedFs), {}, "red-fs");
        const r::PipelineHandle p = slots_pipeline(*dev, *vs, *fs);
        JAGE_CHECK(p.valid());
        st = r::gles_stats(*dev);
        dev->destroy(p);
        dev->pipeline_cache_flush();
        return st;
    };
    const r::GlesStats stored31 = link(make_device(r::DeviceClass::Gl31, dir.path()), false);
    if (!binaries) { std::printf("    GL_NUM_PROGRAM_BINARY_FORMATS is 0: skipped\n"); return; }
    const r::GlesStats first32 = link(make_device(r::DeviceClass::Gl32, dir.path()), true);
    const r::GlesStats second32 = link(make_device(r::DeviceClass::Gl32, dir.path()), true);
    std::printf("    gl31 linked %llu; gl32 on its folder linked %llu, %llu from binaries, %llu refused; a second gl32 %llu from binaries\n",
                static_cast<unsigned long long>(stored31.programs_linked), static_cast<unsigned long long>(first32.programs_linked),
                static_cast<unsigned long long>(first32.programs_from_binary), static_cast<unsigned long long>(first32.binaries_refused),
                static_cast<unsigned long long>(second32.programs_from_binary));
    JAGE_CHECK(stored31.programs_linked == 1 && first32.programs_linked == 1 && first32.programs_from_binary == 0 && first32.binaries_refused == 0);
    JAGE_CHECK(second32.programs_linked == 0 && second32.programs_from_binary == 1);
    std::unique_ptr<r::Device> probe = make_device(r::DeviceClass::Gl32);
    if (probe == nullptr || !stored_head_reachable(*probe)) {
        std::printf("    the driver does not list GL_EXT_gpu_shader5: a binary under the other head is not checked here\n");
        return;
    }
    probe.reset();
    const r::GlesStats other_head = link(make_stored_head_device(dir.path(), nullptr), true);
    JAGE_CHECK(other_head.programs_linked == 1 && other_head.programs_from_binary == 0 && other_head.binaries_refused == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A capture program on gl32: its fragment stage carries the device's head, and it captures what the ladder form's capture does.
JAGE_TEST(gles, a_capture_program_links_on_gl32) {
#if defined(JAGE_RHI_GLES)
    constexpr char vs_text[] = R"(#version 300 es
layout(location = 0) in vec3 position;
layout(std140) uniform JagePush { vec4 offset; } gPush;
out vec3 jage_capture_pos;
out float jage_capture_w;
void main() {
    jage_capture_pos = position * 2.0 + gPush.offset.xyz;
    jage_capture_w = float(gl_VertexID);
    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
}
)";
    std::unique_ptr<r::Device> dev = make_device(r::DeviceClass::Gl32);
    if (dev == nullptr) return;
    JAGE_CHECK(captures_the_named_outputs(*dev, indexed_text(vs_text)));
    JAGE_CHECK(r::validation_count_in_process().messages == 0);
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A program of the indexed form that does not link names the step down and stays the device's failure for the player; gl31 keeps none.
JAGE_TEST(gles, a_program_that_fails_on_gl32_is_kept_as_the_devices_failure) {
#if defined(JAGE_RHI_GLES)
    constexpr char broken_fs[] = R"(#version 300 es
precision highp float;
layout(location = 0) out highp vec4 o;
void main() { o = jage_undefined_colour; }
)";
    for (const r::DeviceClass cls : {r::DeviceClass::Gl32, r::DeviceClass::Gl31}) {
        // a validating driver may report the compile error as a debug message: this device does not validate
        std::unique_ptr<r::Device> dev = make_device(cls, {}, {}, false);
        if (dev == nullptr) continue;
        const bool indexed = cls == r::DeviceClass::Gl32;
        const auto vs = shader(*dev, r::ShaderStage::Vertex, indexed ? indexed_text(kFullVs) : std::string(kFullVs), {}, "full-vs");
        const auto bad = shader(*dev, r::ShaderStage::Fragment, indexed ? indexed_text(broken_fs) : std::string(broken_fs), {}, "broken-fs");
        JAGE_CHECK(r::gles::indexed_form_failure(*dev).empty());
        RhiErrors errors;
        const r::PipelineHandle refused = slots_pipeline(*dev, *vs, *bad);
        std::printf("    %s: %s", r::device_class_name(cls).data(), errors.text.c_str());
        const std::string kept = r::gles::indexed_form_failure(*dev);
        JAGE_CHECK(!refused.valid() && errors.has("full-vs + broken-fs does not link: ") && errors.has("jage_undefined_colour"));
        JAGE_CHECK(errors.has("; the next start takes gl31 (manual 08, \"Start guard\")") == indexed);
        if (indexed) JAGE_CHECK(kept.starts_with("the program full-vs + broken-fs does not link: ") && kept.find("the next start") == std::string::npos);
        else JAGE_CHECK(kept.empty());
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// A minimal facts probe asks a 3.0 context and compiles no indexed sampler probe; a device made while the process runs minimal skips it too.
JAGE_TEST(gles, a_minimal_facts_probe_asks_a_3_0_context_and_runs_no_probe) {
#if defined(JAGE_RHI_GLES)
    if (make_device(r::DeviceClass::Gl30) == nullptr) return;
    r::DeviceFacts f;
    bool got = false;
    std::string line;
    {
        RhiLines lines(jage::core::Severity::Info);
        got = r::gles_device_facts(f, r::FactsProbe::Minimal);
        line = first_line(lines, "gles: ");
    }
    std::printf("    %s\n", line.c_str());
    JAGE_CHECK(got && f.gles && f.probes_skipped && !f.indexed_samplers && line.find("; indexed sampler arrays skipped, ") != std::string::npos);
    r::DeviceFacts none;
    JAGE_CHECK(!r::gles_device_facts(none, r::FactsProbe::None) && !none.gles);
    struct ProcessLevel {
        ProcessLevel() { r::set_process_facts_probe(r::FactsProbe::Minimal); }
        ~ProcessLevel() { r::set_process_facts_probe(r::FactsProbe::Full); }
        ProcessLevel(const ProcessLevel&) = delete;
        ProcessLevel& operator=(const ProcessLevel&) = delete;
    } minimal;
    std::unique_ptr<r::Device> dev;
    {
        RhiLines lines(jage::core::Severity::Info);
        dev = make_device(r::DeviceClass::None);
        line = first_line(lines, "gles: ");
    }
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    JAGE_CHECK(dev->facts().probes_skipped && !dev->facts().indexed_samplers && dev->capabilities().device_class != r::DeviceClass::Gl32 && line.find("indexed sampler arrays skipped") != std::string::npos);
    dev.reset();
    RhiLines warnings(jage::core::Severity::Warning);
    r::DeviceDesc dd;
    dd.backend = r::Backend::Gles;
    dd.prefer_native = false;
    dd.device_class = r::DeviceClass::Gl32;
    JAGE_CHECK(r::create_device(dd) == nullptr);
    const std::string refused = first_line(warnings, "no OpenGL ES device: ");
    std::printf("    %s\n", refused.c_str());
    // on a driver the list caps (llvmpipe) the cap refuses the named gl32 first; JAGE_GLES_IGNORE_CLASS_CAP=1 reaches the skip
    std::string row, lift;
    const r::DeviceClass cap = r::gles_class_cap(f, &row);
    if (cap != r::DeviceClass::None && !(jage::platform::get_fault_switch("JAGE_GLES_IGNORE_CLASS_CAP", lift) && lift == "1")) {
        JAGE_CHECK(refused == "no OpenGL ES device: the class gl32 is capped at " + std::string(r::device_class_name(cap)) + " for this driver by the driver list (" + row + ")");
        return;
    }
    JAGE_CHECK(refused.find("the class gl32 needs OpenGL ES 3.2 or GL_EXT_gpu_shader5") != std::string::npos &&
               refused.ends_with("; the probe was skipped after a facts probe that died (manual 08, \"Start guard\")"));
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

#if defined(JAGE_RHI_GLES)
namespace {

struct Norm16 { r::Format format; std::uint32_t channels; };
constexpr Norm16 kNorm16[] = {{r::Format::R16Unorm, 1}, {r::Format::RG16Unorm, 2}, {r::Format::RGBA16Unorm, 4}};

// Texel i's channel ch of a 16-bit unorm ramp: every level once in channel 0 over 65536 texels.
std::uint16_t norm16_level(std::uint32_t i, std::uint32_t ch) {
    const std::uint32_t v[4] = {i, 65535u - i, i * 257u, i ^ 0xA55Au};
    return static_cast<std::uint16_t>(v[ch] & 65535u);
}

std::vector<std::uint8_t> norm16_ramp(std::uint32_t texels, std::uint32_t channels) {
    std::vector<std::uint8_t> out(std::size_t{texels} * channels * 2);
    for (std::uint32_t i = 0; i < texels; ++i)
        for (std::uint32_t ch = 0; ch < channels; ++ch) {
            const std::uint16_t v = norm16_level(i, ch);
            std::memcpy(out.data() + (std::size_t{i} * channels + ch) * 2, &v, 2);
        }
    return out;
}

// Mip 0 of `t`, in state `from`, through copy_texture_to_buffer, its rows tightly packed.
std::vector<std::uint8_t> read_texture(r::Device& dev, r::TextureHandle t, std::uint32_t w, std::uint32_t h, std::uint32_t bpp, r::ResourceState from) {
    const std::uint32_t pitch = r::texture_copy_pitch(w * bpp);
    r::BufferDesc bd;
    bd.size = std::uint64_t{pitch} * h;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    bd.name = "norm16-readback";
    const r::BufferHandle buf = dev.create_buffer(bd);
    run(dev, [&](r::CommandList& cl) {
        if (from != r::ResourceState::CopySource) {
            const r::TextureBarrier tb{t, from, r::ResourceState::CopySource};
            cl.barrier({&tb, 1}, {});
        }
        r::TextureRegion region;
        region.width = w;
        region.height = h;
        cl.copy_texture_to_buffer(t, region, buf, 0, pitch);
    });
    std::vector<std::uint8_t> out(std::size_t{w} * h * bpp);
    const auto* bytes = static_cast<const std::uint8_t*>(dev.map(buf));
    for (std::uint32_t y = 0; y < h; ++y) std::memcpy(out.data() + std::size_t{y} * w * bpp, bytes + std::size_t{y} * pitch, std::size_t{w} * bpp);
    dev.unmap(buf);
    dev.destroy(buf);
    return out;
}

}  // namespace
#endif

// EXT_texture_norm16 makes R16, RG16 and RGBA16 sampled, filterable and color-renderable together: the device reports the three as one.
JAGE_TEST(gles, norm16_formats_filter_and_render_where_the_extension_samples_them) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        for (const Norm16& n : kNorm16) {
            const bool sampled = dev->supports_format(n.format, r::TextureUsage::Sampled);
            const bool linear = dev->supports_format(n.format, r::TextureUsage::Sampled | r::TextureUsage::SampledLinear);
            const bool render = dev->supports_format(n.format, r::TextureUsage::Sampled | r::TextureUsage::RenderTarget);
            std::printf("    %s %s: sampled %d, linear %d, render %d\n", class_name(cls), r::format_name(n.format).data(), sampled, linear, render);
            JAGE_CHECK(linear == sampled && render == sampled);
            JAGE_CHECK(!dev->supports_format(n.format, r::TextureUsage::Sampled | r::TextureUsage::Storage));
        }
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// R16 and RG16 read back through RGBA with UNSIGNED_SHORT, the one pair OpenGL ES takes for them; a 5 x 3 texture pads each row of the copy.
JAGE_TEST(gles, norm16_textures_read_back_their_bytes) {
#if defined(JAGE_RHI_GLES)
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        for (const Norm16& n : kNorm16) {
            if (!dev->supports_format(n.format, r::TextureUsage::Sampled | r::TextureUsage::CopySource)) {
                std::printf("    %s %s: the driver has no EXT_texture_norm16, skipped\n", class_name(cls), r::format_name(n.format).data());
                continue;
            }
            constexpr std::uint32_t kW = 5, kH = 3;
            std::vector<std::uint8_t> src = norm16_ramp(kW * kH, n.channels);
            for (std::size_t i = 0; i < src.size(); ++i) src[i] = static_cast<std::uint8_t>(src[i] ^ (i * 37u));
            r::TextureDesc td;
            td.format = n.format;
            td.width = kW;
            td.height = kH;
            td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
            td.upload_state = r::ResourceState::ShaderRead;
            td.name = "norm16-readback-source";
            const r::TextureHandle t = dev->create_texture(td, src);
            JAGE_CHECK(t.valid());
            const std::uint64_t gl_errors = dev->gpu_errors();
            const std::vector<std::uint8_t> got = read_texture(*dev, t, kW, kH, n.channels * 2, r::ResourceState::ShaderRead);
            std::uint32_t off = 0;
            for (std::size_t i = 0; i < src.size(); ++i) off += got[i] != src[i] ? 1u : 0u;
            std::printf("    %s %s: %u of %zu bytes off\n", class_name(cls), r::format_name(n.format).data(), off, src.size());
            JAGE_CHECK(off == 0 && dev->gpu_errors() == gl_errors);
            dev->destroy(t);
        }
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

// Every level of the three formats reaches a fragment stage exactly: texelFetch of a 256 x 256 ramp written into an RGBA16 target and read back.
JAGE_TEST(gles, norm16_texels_reach_a_fragment_stage_bit_exact) {
#if defined(JAGE_RHI_GLES)
    constexpr char fs_text[] = R"(#version 300 es
precision highp float;
uniform highp sampler2D gParam;
layout(location = 0) out highp vec4 o;
void main() { o = texelFetch(gParam, ivec2(gl_FragCoord.xy), 0); }
)";
    const r::ShaderBinding fs_bindings[] = {{"gParam", r::BindingKind::Texture, g::kParameterSet, 0, 1, false}};
    constexpr std::uint32_t kSide = 256, kTexels = kSide * kSide;
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        if (!dev->supports_format(r::Format::RGBA16Unorm, r::TextureUsage::Sampled | r::TextureUsage::RenderTarget)) {
            std::printf("    %s: the driver has no EXT_texture_norm16, skipped\n", class_name(cls));
            continue;
        }
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, fs_text, fs_bindings, "norm16-fetch-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_formats[0] = r::Format::RGBA16Unorm;
        pd.color_count = 1;
        const r::PipelineHandle p = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(p.valid());
        r::TextureDesc cd;
        cd.format = r::Format::RGBA16Unorm;
        cd.width = cd.height = kSide;
        cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        cd.name = "norm16-target";
        const r::TextureHandle color = dev->create_texture(cd);
        JAGE_CHECK(color.valid());
        for (const Norm16& n : kNorm16) {
            r::TextureDesc td;
            td.format = n.format;
            td.width = td.height = kSide;
            td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest;
            td.upload_state = r::ResourceState::ShaderRead;
            td.name = "norm16-ramp";
            const r::TextureHandle t = dev->create_texture(td, norm16_ramp(kTexels, n.channels));
            JAGE_CHECK(t.valid());
            run(*dev, [&](r::CommandList& cl) {
                const r::TextureBarrier tb{color, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
                cl.barrier({&tb, 1}, {});
                cl.begin_render_pass(pass_into(color, 0, "norm16-fetch"));
                cl.set_pipeline(p);
                cl.set_parameter_texture(r::BindingKind::Texture, 0, t, r::TextureRange{0, 1});
                cl.draw(3, 1, 0, 0);
                cl.end_render_pass();
                const r::TextureBarrier to_copy{color, r::ResourceState::RenderTarget, r::ResourceState::CopySource};
                cl.barrier({&to_copy, 1}, {});
            });
            const std::vector<std::uint8_t> got = read_texture(*dev, color, kSide, kSide, 8, r::ResourceState::CopySource);
            std::uint32_t wrong = 0;
            for (std::uint32_t y = 0; y < kSide; ++y)
                for (std::uint32_t x = 0; x < kSide; ++x) {
                    // the copy's row y is the target's row at gl_FragCoord.y = y + 0.5, which fetched the ramp's row y
                    const std::uint32_t i = y * kSide + x;
                    for (std::uint32_t ch = 0; ch < 4; ++ch) {
                        const std::uint16_t want = ch < n.channels ? norm16_level(i, ch) : ch == 3 ? std::uint16_t{65535} : std::uint16_t{0};
                        std::uint16_t v = 0;
                        std::memcpy(&v, got.data() + (std::size_t{y} * kSide + x) * 8 + ch * 2, 2);
                        wrong += v != want ? 1u : 0u;
                    }
                }
            std::printf("    %s %s: %u of %u values off\n", class_name(cls), r::format_name(n.format).data(), wrong, kTexels * 4);
            JAGE_CHECK(wrong == 0);
            dev->destroy(t);
        }
        dev->destroy(color);
        dev->destroy(p);
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}

JAGE_TEST(gles, differing_target_blend_or_mask_is_refused) {
#if defined(JAGE_RHI_GLES)
    constexpr char fs_text[] = R"(#version 300 es
precision highp float;
layout(location = 0) out highp vec4 o0;
layout(location = 1) out highp vec4 o1;
layout(location = 2) out highp vec4 o2;
void main() { o0 = vec4(1.0, 0.0, 0.0, 0.5); o1 = vec4(0.0, 1.0, 0.0, 1.0); o2 = vec4(0.0, 0.0, 1.0, 1.0); }
)";
    for (const r::DeviceClass cls : kClasses) {
        std::unique_ptr<r::Device> dev = make_device(cls);
        if (dev == nullptr) return;
        JAGE_CHECK(!dev->capabilities().independent_blend);
        auto vs = shader(*dev, r::ShaderStage::Vertex, kFullVs, {}, "full-vs");
        auto fs = shader(*dev, r::ShaderStage::Fragment, fs_text, {}, "mrt-fs");
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs.get();
        pd.fragment = fs.get();
        pd.color_count = 3;
        pd.color_formats[0] = pd.color_formats[1] = pd.color_formats[2] = r::Format::RGBA8Unorm;
        r::BlendState b;
        b.enabled = true;
        b.src_color = r::BlendFactor::SrcAlpha;
        b.dst_color = r::BlendFactor::OneMinusSrcAlpha;
        b.write_mask = 0x7;
        pd.blend[0] = pd.blend[1] = pd.blend[2] = b;
        pd.name = "same-blend";
        const r::PipelineHandle same = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(same.valid());
        if (same.valid()) dev->destroy(same);
        pd.blend[1].enabled = false;
        pd.name = "diff-blend-t1";
        {
            RhiErrors refused;
            JAGE_CHECK(!dev->create_graphics_pipeline(pd).valid());
            JAGE_CHECK(refused.has("diff-blend-t1") && refused.has("colour target 1") && refused.has("independent blend"));
        }
        pd.blend[1] = b;
        pd.blend[2].write_mask = 0;
        pd.name = "diff-mask-t2";
        {
            RhiErrors refused;
            JAGE_CHECK(!dev->create_graphics_pipeline(pd).valid());
            JAGE_CHECK(refused.has("diff-mask-t2") && refused.has("colour target 2") && refused.has("independent blend"));
        }
    }
#else
    std::printf("    no OpenGL ES backend in this build: skipped\n");
#endif
}
