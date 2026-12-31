// Zero-copy Metal CVPixelBufferRef external frame images (manual 08, "External frame images").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "flat_shader.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>

#include "../src/metal/metal_faults.hpp"
#endif

namespace r = jage::rhi;

#if defined(__APPLE__)
namespace {

// Full-range ITU-T T.871 BT.601 RGB [0..1] -> Y, Cb, Cr [0..255] matching external_image_ycbcr.slang.
void rgb_to_ycbcr_full_bt601(std::uint8_t r8, std::uint8_t g8, std::uint8_t b8, std::uint8_t& y, std::uint8_t& cb, std::uint8_t& cr) {
    const double rf = static_cast<double>(r8) / 255.0;
    const double gf = static_cast<double>(g8) / 255.0;
    const double bf = static_cast<double>(b8) / 255.0;
    const double yf = 0.299 * rf + 0.587 * gf + 0.114 * bf;
    const double cbf = -0.168736 * rf - 0.331264 * gf + 0.5 * bf + 0.5;
    const double crf = 0.5 * rf - 0.418688 * gf - 0.081312 * bf + 0.5;
    const auto q = [](double v) -> std::uint8_t {
        return static_cast<std::uint8_t>(std::clamp(std::round(v * 255.0), 0.0, 255.0));
    };
    y = q(yf);
    cb = q(cbf);
    cr = q(crf);
}

// IEEE-754 half-precision float decode for RGBA16Float readback verification.
float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = (static_cast<std::uint32_t>(h) & 0x8000u) << 16;
    const std::uint32_t exp = (static_cast<std::uint32_t>(h) >> 10) & 0x1Fu;
    const std::uint32_t mant = static_cast<std::uint32_t>(h) & 0x03FFu;
    std::uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) bits = sign;
        else {
            std::uint32_t m = mant;
            int e = -14;
            while ((m & 0x0400u) == 0) { m <<= 1; --e; }
            m &= 0x03FFu;
            bits = sign | (static_cast<std::uint32_t>(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof out);
    return out;
}

float linear_to_srgb(float c) {
    const float v = std::clamp(c, 0.0f, 1.0f);
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}

struct ScopedPixelBuffer {
    CVPixelBufferRef ref = nullptr;
    ~ScopedPixelBuffer() { if (ref != nullptr) CVPixelBufferRelease(ref); }
};

bool make_color_bar_pixel_buffer(std::uint32_t width, std::uint32_t height, const std::array<std::array<std::uint8_t, 3>, 4>& bars, ScopedPixelBuffer& out) {
    CFDictionaryRef empty = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void* keys[1] = {kCVPixelBufferIOSurfacePropertiesKey};
    const void* vals[1] = {empty};
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const CVReturn rc = CVPixelBufferCreate(kCFAllocatorDefault, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, attrs, &out.ref);
    CFRelease(attrs);
    CFRelease(empty);
    if (rc != kCVReturnSuccess || out.ref == nullptr) return false;
    if (CVPixelBufferLockBaseAddress(out.ref, 0) != kCVReturnSuccess) return false;
    auto* y_base = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(out.ref, 0));
    const std::size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(out.ref, 0);
    auto* uv_base = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(out.ref, 1));
    const std::size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(out.ref, 1);
    const std::uint32_t bar_w = width / 4;
    for (std::uint32_t row = 0; row < height; ++row) {
        std::uint8_t* yr = y_base + row * y_stride;
        for (std::uint32_t col = 0; col < width; ++col) {
            const std::size_t b = std::min<std::size_t>(3, col / bar_w);
            std::uint8_t y = 0, cb = 0, cr = 0;
            rgb_to_ycbcr_full_bt601(bars[b][0], bars[b][1], bars[b][2], y, cb, cr);
            yr[col] = y;
        }
    }
    const std::uint32_t ch = height / 2, cw = width / 2;
    for (std::uint32_t row = 0; row < ch; ++row) {
        std::uint8_t* uvr = uv_base + row * uv_stride;
        for (std::uint32_t col = 0; col < cw; ++col) {
            const std::size_t b = std::min<std::size_t>(3, (col * 2) / bar_w);
            std::uint8_t y = 0, cb = 0, cr = 0;
            rgb_to_ycbcr_full_bt601(bars[b][0], bars[b][1], bars[b][2], y, cb, cr);
            uvr[col * 2 + 0] = cb;
            uvr[col * 2 + 1] = cr;
        }
    }
    CVPixelBufferUnlockBaseAddress(out.ref, 0);
    return true;
}

}  // namespace
#endif

// Acceptance: zero-copy CVPixelBufferRef import/dedup, pre-warm, multi-attachment pass + scene draw, BGRA8Unorm, multi-list submit, early-drop cleanup, 0 errors.
JAGE_TEST(metal_external_image, zero_copy_cvpixelbuffer_import_draw_multilist_and_release) {
#if !defined(__APPLE__)
    std::printf("    skipped: Metal external image test is Apple-only\n");
    return;
#else
    r::DeviceDesc dd;
    dd.validation = true;
    dd.name = "metal-external-image-test";
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "Metal external image test");
    if (!dev) return;
    if (dev->capabilities().backend != r::Backend::Metal) {
        std::printf("    skipped: native backend is not Metal\n");
        return;
    }
    std::size_t rhi_errors = 0;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.subsystem == "rhi" && d.severity == jage::core::Severity::Error) {
            ++(*static_cast<std::size_t*>(u));
            std::printf("    [rhi error] %.*s\n", static_cast<int>(d.message.size()), d.message.data());
        }
    }, &rhi_errors);

    JAGE_CHECK(dev->supports_external_images());
    if (!dev->supports_external_images()) { jage::test::install_sink(); return; }

    // pre-warm ahead of the first camera frame
    dev->prepare_external_image_draw(r::Format::RGBA16Float, 1);
    JAGE_CHECK(dev->external_image_stats().conversions == 1);

    constexpr std::uint32_t kW = 64, kH = 32;
    const std::array<std::array<std::uint8_t, 3>, 4> bars_a = {{{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255}}};
    const std::array<std::array<std::uint8_t, 3>, 4> bars_b = {{{255, 255, 0}, {255, 255, 0}, {255, 255, 0}, {255, 255, 0}}};
    ScopedPixelBuffer pb_a, pb_b;
    JAGE_CHECK(make_color_bar_pixel_buffer(kW, kH, bars_a, pb_a));
    JAGE_CHECK(make_color_bar_pixel_buffer(kW, kH, bars_b, pb_b));

    r::ExternalImageInfo info1{}, info2{};
    const r::TextureHandle h_a1 = dev->import_external_image(pb_a.ref, info1);
    const r::TextureHandle h_a2 = dev->import_external_image(pb_a.ref, info2);
    JAGE_CHECK(h_a1.valid() && h_a1 == h_a2);
    JAGE_CHECK(info1.width == kW && info1.height == kH && info1.format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
    JAGE_CHECK(dev->external_image_stats().imported == 1 && dev->external_image_stats().held == 1);

    // 1. Multi-attachment forward pass (RGBA16Float + RG16Float + R32Float + D32Float) + regular flat scene draw in the same pass
    auto make_rt = [&](r::Format fmt, std::uint32_t usage, std::string_view name) {
        r::TextureDesc td;
        td.width = kW; td.height = kH; td.format = fmt; td.usage = usage; td.name = name;
        return dev->create_texture(td);
    };
    auto make_rb = [&](std::uint64_t bytes, std::string_view name) {
        r::BufferDesc bd;
        bd.size = bytes; bd.usage = r::BufferUsage::CopyDest; bd.memory = r::MemoryKind::Readback; bd.name = name;
        return dev->create_buffer(bd);
    };
    const r::TextureHandle c0 = make_rt(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::CopySource, "ext-c0");
    const r::TextureHandle c1 = make_rt(r::Format::RG16Float, r::TextureUsage::RenderTarget | r::TextureUsage::CopySource, "ext-c1");
    const r::TextureHandle c2 = make_rt(r::Format::R32Float, r::TextureUsage::RenderTarget | r::TextureUsage::CopySource, "ext-c2");
    const r::TextureHandle depth = make_rt(r::Format::D32Float, r::TextureUsage::DepthStencil, "ext-depth");

    std::vector<r::ShaderBinding> vb, fb;
    std::unique_ptr<r::ShaderObject> flat_vs = r::testing::flat_shader(*dev, jage::shaders::Target::Metal, "vsMain", r::ShaderStage::Vertex, vb);
    std::unique_ptr<r::ShaderObject> flat_fs = r::testing::flat_shader(*dev, jage::shaders::Target::Metal, "fsMain", r::ShaderStage::Fragment, fb);
    JAGE_CHECK(flat_vs != nullptr && flat_fs != nullptr);
    const r::VertexAttribute vattrs[1] = {r::VertexAttribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}};
    const r::VertexBufferLayout vbufs[1] = {r::VertexBufferLayout{12, false, false}};
    r::GraphicsPipelineDesc gpd;
    gpd.vertex = flat_vs.get();
    gpd.fragment = flat_fs.get();
    gpd.color_count = 3;
    gpd.color_formats[0] = r::Format::RGBA16Float;
    gpd.color_formats[1] = r::Format::RG16Float;
    gpd.color_formats[2] = r::Format::R32Float;
    gpd.blend[1].write_mask = 0;
    gpd.blend[2].write_mask = 0;
    gpd.depth_format = r::Format::D32Float;
    gpd.depth.test = true;
    gpd.depth.write = true;
    gpd.depth.compare = r::CompareOp::LessEqual;
    gpd.attributes = vattrs;
    gpd.vertex_buffers = vbufs;
    gpd.name = "ext-flat-overlay";
    const r::PipelineHandle flat_pipe = dev->create_graphics_pipeline(gpd);
    JAGE_CHECK(flat_pipe.valid());
    // small triangle in bottom-right corner (NDC x in [0.6, 0.95], y in [-0.95, -0.6]) to verify scene draw works after draw_external_image resets pipeline_
    const float tri_verts[9] = {0.6f, -0.95f, 0.5f, 0.95f, -0.95f, 0.5f, 0.775f, -0.6f, 0.5f};
    r::BufferDesc vbd;
    vbd.size = sizeof tri_verts; vbd.usage = r::BufferUsage::Vertex; vbd.memory = r::MemoryKind::Device; vbd.name = "ext-vbuf";
    const r::BufferHandle vbuf = dev->create_buffer(vbd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(tri_verts), sizeof tri_verts));

    const std::uint32_t p0 = r::texture_copy_pitch(kW * 8);
    const std::uint32_t p1 = r::texture_copy_pitch(kW * 4);
    const std::uint32_t p2 = r::texture_copy_pitch(kW * 4);
    const r::BufferHandle rb0 = make_rb(static_cast<std::uint64_t>(p0) * kH, "rb0");
    const r::BufferHandle rb1 = make_rb(static_cast<std::uint64_t>(p1) * kH, "rb1");
    const r::BufferHandle rb2 = make_rb(static_cast<std::uint64_t>(p2) * kH, "rb2");

    const float uv_id[8] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
    r::CommandList* cmd = dev->create_command_list(r::QueueType::Graphics, "ext-multi-att");
    cmd->begin();
    JAGE_CHECK(cmd->acquire_external_image(h_a1));
    JAGE_CHECK(!cmd->convert_external_image(h_a1, c0));
    r::RenderPassDesc rp;
    rp.color_count = 3;
    rp.colors[0] = {c0, {}, 0, 0, r::LoadOp::Clear, r::StoreOp::Store, {0, 0, 0, 1}};
    rp.colors[1] = {c1, {}, 0, 0, r::LoadOp::Clear, r::StoreOp::Store, {0.25f, 0.75f, 0, 1}};
    rp.colors[2] = {c2, {}, 0, 0, r::LoadOp::Clear, r::StoreOp::Store, {0.5f, 0, 0, 1}};
    rp.depth = {depth, r::LoadOp::Clear, r::StoreOp::DontCare, 1.0f, 0};
    rp.name = "ext-forward";
    cmd->begin_render_pass(rp);
    JAGE_CHECK(cmd->draw_external_image(h_a1, std::span<const float, 8>(uv_id)));
    // regular scene draw immediately after draw_external_image in the same pass
    cmd->set_pipeline(flat_pipe);
    cmd->set_vertex_buffer(0, vbuf, 0);
    const float push[8] = {0.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    cmd->push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
    cmd->draw(3, 1, 0, 0);
    cmd->end_render_pass();
    cmd->release_external_image(h_a1);
    cmd->copy_texture_to_buffer(c0, r::TextureRegion{}, rb0, 0, p0);
    cmd->copy_texture_to_buffer(c1, r::TextureRegion{}, rb1, 0, p1);
    cmd->copy_texture_to_buffer(c2, r::TextureRegion{}, rb2, 0, p2);
    cmd->end();
    r::CommandList* one[1] = {cmd};
    const std::uint64_t f1 = dev->submit(r::QueueType::Graphics, one);
    dev->wait(r::QueueType::Graphics, f1);

    const auto* m0 = static_cast<const std::uint8_t*>(dev->map(rb0));
    const auto* m1 = static_cast<const std::uint8_t*>(dev->map(rb1));
    const auto* m2 = static_cast<const std::uint8_t*>(dev->map(rb2));
    // sample top half (row 8) centers of each bar: all 4 BT.601 bars within <= 2/255 in sRGB space
    for (std::size_t b = 0; b < 4; ++b) {
        const std::uint32_t x = static_cast<std::uint32_t>(b * 16 + 8);
        const std::uint16_t* px = reinterpret_cast<const std::uint16_t*>(m0 + 8 * p0 + x * 8);
        for (int ch = 0; ch < 3; ++ch) {
            const float srgb = linear_to_srgb(half_to_float(px[ch])) * 255.0f;
            const float want = static_cast<float>(bars_a[b][static_cast<std::size_t>(ch)]);
            JAGE_CHECK(std::fabs(srgb - want) <= 2.0f);
        }
    }
    // verify regular scene draw wrote cyan (0, 1, 1) at bottom-right triangle center (x=56, y=28)
    {
        const std::uint16_t* px = reinterpret_cast<const std::uint16_t*>(m0 + 28 * p0 + 56 * 8);
        JAGE_CHECK(half_to_float(px[0]) < 0.05f && half_to_float(px[1]) > 0.95f && half_to_float(px[2]) > 0.95f);
    }
    // verify secondary attachments kept clear values (MTLColorWriteMaskNone)
    {
        const std::uint16_t* g1 = reinterpret_cast<const std::uint16_t*>(m1 + 8 * p1 + 8 * 4);
        JAGE_CHECK(std::fabs(half_to_float(g1[0]) - 0.25f) < 1e-2f && std::fabs(half_to_float(g1[1]) - 0.75f) < 1e-2f);
        float d2 = 0.0f;
        std::memcpy(&d2, m2 + 8 * p2 + 8 * 4, sizeof d2);
        JAGE_CHECK(std::fabs(d2 - 0.5f) < 1e-4f);
    }
    dev->unmap(rb0); dev->unmap(rb1); dev->unmap(rb2);

    // 2. BGRA8Unorm pass (fsBackgroundYCbCrEncoded) + multi-list submit (lists.size() == 2) with Buffer A then Buffer B
    const r::TextureHandle bgra_a = make_rt(r::Format::BGRA8Unorm, r::TextureUsage::RenderTarget | r::TextureUsage::CopySource, "ext-bgra-a");
    const r::TextureHandle bgra_b = make_rt(r::Format::BGRA8Unorm, r::TextureUsage::RenderTarget | r::TextureUsage::CopySource, "ext-bgra-b");
    const std::uint32_t pb_pitch = r::texture_copy_pitch(kW * 4);
    const r::BufferHandle rba = make_rb(static_cast<std::uint64_t>(pb_pitch) * kH, "rba");
    const r::BufferHandle rbb = make_rb(static_cast<std::uint64_t>(pb_pitch) * kH, "rbb");

    r::CommandList* l0 = dev->create_command_list(r::QueueType::Graphics, "ext-list0");
    l0->begin();
    JAGE_CHECK(l0->acquire_external_image(h_a1));
    r::RenderPassDesc rpa;
    rpa.color_count = 1;
    rpa.colors[0] = {bgra_a, {}, 0, 0, r::LoadOp::Clear, r::StoreOp::Store, {0, 0, 0, 1}};
    l0->begin_render_pass(rpa);
    JAGE_CHECK(l0->draw_external_image(h_a1, std::span<const float, 8>(uv_id)));
    l0->end_render_pass();
    l0->copy_texture_to_buffer(bgra_a, r::TextureRegion{}, rba, 0, pb_pitch);
    l0->end();

    // import Buffer B (replacing current_external_ while l0 still retains Buffer A for intermediate command buffer)
    r::ExternalImageInfo info_b{};
    const r::TextureHandle h_b = dev->import_external_image(pb_b.ref, info_b);
    JAGE_CHECK(h_b.valid() && h_b != h_a1);

    r::CommandList* l1 = dev->create_command_list(r::QueueType::Graphics, "ext-list1");
    l1->begin();
    JAGE_CHECK(l1->acquire_external_image(h_b));
    r::RenderPassDesc rpb;
    rpb.color_count = 1;
    rpb.colors[0] = {bgra_b, {}, 0, 0, r::LoadOp::Clear, r::StoreOp::Store, {0, 0, 0, 1}};
    l1->begin_render_pass(rpb);
    JAGE_CHECK(l1->draw_external_image(h_b, std::span<const float, 8>(uv_id)));
    l1->end_render_pass();
    l1->copy_texture_to_buffer(bgra_b, r::TextureRegion{}, rbb, 0, pb_pitch);
    l1->end();

    r::CommandList* pair[2] = {l0, l1};
    const std::uint64_t f2 = dev->submit(r::QueueType::Graphics, pair);
    dev->wait(r::QueueType::Graphics, f2);

    const auto* ma = static_cast<const std::uint8_t*>(dev->map(rba));
    const auto* mb = static_cast<const std::uint8_t*>(dev->map(rbb));
    for (std::size_t b = 0; b < 4; ++b) {
        const std::uint32_t x = static_cast<std::uint32_t>(b * 16 + 8);
        const std::uint8_t* pa = ma + 16 * pb_pitch + x * 4;
        // BGRA byte order
        JAGE_CHECK(std::abs(static_cast<int>(pa[2]) - static_cast<int>(bars_a[b][0])) <= 2);
        JAGE_CHECK(std::abs(static_cast<int>(pa[1]) - static_cast<int>(bars_a[b][1])) <= 2);
        JAGE_CHECK(std::abs(static_cast<int>(pa[0]) - static_cast<int>(bars_a[b][2])) <= 2);
    }
    {
        const std::uint8_t* pb_px = mb + 16 * pb_pitch + 32 * 4;
        JAGE_CHECK(std::abs(static_cast<int>(pb_px[2]) - 255) <= 2 && std::abs(static_cast<int>(pb_px[1]) - 255) <= 2 && std::abs(static_cast<int>(pb_px[0]) - 0) <= 2);
    }
    dev->unmap(rba); dev->unmap(rbb);

    // 3. Early-drop cleanup: refused submit + unsubmitted destroyed list must release all external images
    r::CommandList* l_refused = dev->create_command_list(r::QueueType::Graphics, "ext-refused");
    l_refused->begin();
    l_refused->begin_render_pass(rpb);
    JAGE_CHECK(l_refused->draw_external_image(h_b, std::span<const float, 8>(uv_id)));
    l_refused->end_render_pass();
    l_refused->end();
    r::metal_faults::refuse_submits(1);
    r::CommandList* refused_arr[1] = {l_refused};
    (void)dev->submit(r::QueueType::Graphics, refused_arr);

    r::CommandList* l_dropped = dev->create_command_list(r::QueueType::Graphics, "ext-dropped");
    l_dropped->begin();
    l_dropped->begin_render_pass(rpb);
    JAGE_CHECK(l_dropped->draw_external_image(h_b, std::span<const float, 8>(uv_id)));
    l_dropped->end_render_pass();
    l_dropped->end();
    dev->destroy_command_list(l_dropped);

    dev->release_external_images();
    dev->wait_idle();
    const r::ExternalImageStats st = dev->external_image_stats();
    JAGE_CHECK(st.held == 0 && st.imported == 2 && st.released == st.imported && st.conversions == 1 && st.converted >= 3);
    JAGE_CHECK(dev->gpu_errors() == 0 && rhi_errors == 0);

    dev->destroy_command_list(cmd);
    dev->destroy_command_list(l0);
    dev->destroy_command_list(l1);
    dev->destroy_command_list(l_refused);
    dev->destroy(c0); dev->destroy(c1); dev->destroy(c2); dev->destroy(depth);
    dev->destroy(bgra_a); dev->destroy(bgra_b);
    dev->destroy(vbuf); dev->destroy(flat_pipe);
    dev->destroy(rb0); dev->destroy(rb1); dev->destroy(rb2); dev->destroy(rba); dev->destroy(rbb);
    jage::test::install_sink();
#endif
}
