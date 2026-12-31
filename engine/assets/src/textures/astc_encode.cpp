// ASTC encoding through Arm's astcenc: jage_assets_astc, linked by editor and bake binaries only (manual 10, "ASTC").
#include <algorithm>
#include <cstring>

#include "astcenc.h"
#include "jage/assets/texture.hpp"
#include "jage/jobs/jobs.hpp"

static_assert(jage::assets::kAstcEncoderRelease == std::string_view(JAGE_ASTCENC_VERSION), "texture.hpp names the astcenc release cmake/JageAstcEncoder.cmake pins");

namespace jage::assets {
namespace {

// Strips of whole block rows encode alone: a block reads only its own texels, so the bytes do not depend on the split or the thread count.
constexpr std::uint32_t kStripBlockRows = 8;

struct Context {
    astcenc_context* ctx = nullptr;
    Context() = default;
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    ~Context() { if (ctx != nullptr) astcenc_context_free(ctx); }
};

float preset(int quality) noexcept { return quality <= 0 ? ASTCENC_PRE_FAST : quality == 1 ? ASTCENC_PRE_MEDIUM : ASTCENC_PRE_THOROUGH; }

bool encode(const Image& src, TextureRole role, rhi::Format format, int quality, std::vector<std::uint8_t>& out, std::string& error) {
    const std::uint32_t bw = rhi::format_block_width(format), bh = rhi::format_block_height(format);
    if (!rhi::format_is_astc(format) || src.format != PixelFormat::RGBA8 || src.width == 0 || src.height == 0) { error = "encode_astc: an RGBA8 image and an ASTC format"; return false; }
    const bool srgb = rhi::format_is_srgb(format);
    // the channel layout of the role, as the shaders read the BC formats: normals x and y in red and green (BC5), one channel in red (BC4)
    const bool normal = role == TextureRole::Normal, single = role == TextureRole::Roughness || role == TextureRole::Metallic || role == TextureRole::Height;
    std::vector<std::uint8_t> prepared;
    if (normal || single) {
        prepared = src.pixels;
        for (std::size_t i = 0; i < prepared.size(); i += 4) {
            if (normal) prepared[i + 2] = 0;
            else prepared[i + 1] = prepared[i + 2] = prepared[i];
            prepared[i + 3] = 255;
        }
    }
    // astcenc reads the texels and never writes them
    std::uint8_t* const texels = prepared.empty() ? const_cast<std::uint8_t*>(src.pixels.data()) : prepared.data();
    astcenc_config cfg{};
    if (astcenc_config_init(srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR, bw, bh, 1, preset(quality), 0, &cfg) != ASTCENC_SUCCESS) { error = "encode_astc: astcenc refuses the configuration"; return false; }
    if (normal) cfg.cw_b_weight = 0.0f;
    const std::uint32_t blocks_x = (src.width + bw - 1) / bw, blocks_y = (src.height + bh - 1) / bh;
    const std::uint32_t strips = (blocks_y + kStripBlockRows - 1) / kStripBlockRows;
    out.assign(static_cast<std::size_t>(blocks_x) * blocks_y * 16, 0);
    const astcenc_swizzle swizzle{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    std::vector<astcenc_error> results(strips, ASTCENC_SUCCESS);
    // each call a context of its own from the same configuration, one thread: astcenc's contexts share nothing
    const auto encode_strips = [&](std::size_t begin, std::size_t end) {
        Context ctx;
        if (const astcenc_error e = astcenc_context_alloc(&cfg, 1, &ctx.ctx, nullptr); e != ASTCENC_SUCCESS) { for (std::size_t s = begin; s < end; ++s) results[s] = e; return; }
        for (std::size_t s = begin; s < end; ++s) {
            const std::uint32_t row0 = static_cast<std::uint32_t>(s) * kStripBlockRows * bh;
            const std::uint32_t rows = std::min(src.height - row0, kStripBlockRows * bh);
            void* slice = texels + static_cast<std::size_t>(row0) * src.width * 4;
            astcenc_image image{src.width, rows, 1, ASTCENC_TYPE_U8, &slice};
            std::uint8_t* dst = out.data() + static_cast<std::size_t>(s) * kStripBlockRows * blocks_x * 16;
            const std::size_t len = static_cast<std::size_t>((rows + bh - 1) / bh) * blocks_x * 16;
            results[s] = astcenc_compress_image(ctx.ctx, &image, &swizzle, dst, len, 0);
            (void)astcenc_compress_reset(ctx.ctx);
        }
    };
    if (jobs::started() && strips > 1) {
        jobs::Counter done;
        jobs::ParallelForDesc pf;
        pf.name = "astc-encode";
        pf.subsystem = "assets";
        pf.count = strips;
        pf.signal = &done;
        pf.fn = encode_strips;
        jobs::parallel_for(std::move(pf));
        jobs::wait(done);
    } else {
        encode_strips(0, strips);
    }
    for (const astcenc_error e : results) if (e != ASTCENC_SUCCESS) { error = std::string("encode_astc: ") + astcenc_get_error_string(e); return false; }
    return true;
}

bool decode_reference(rhi::Format format, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> bytes, Image& out, std::string& error) {
    const std::uint32_t bw = rhi::format_block_width(format), bh = rhi::format_block_height(format);
    if (!rhi::format_is_astc(format) || width == 0 || height == 0 || bytes.size() < static_cast<std::size_t>((width + bw - 1) / bw) * ((height + bh - 1) / bh) * 16) { error = "decode_astc_reference: an ASTC format and its bytes"; return false; }
    const bool srgb = rhi::format_is_srgb(format);
    astcenc_config cfg{};
    Context ctx;
    if (astcenc_config_init(srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR, bw, bh, 1, ASTCENC_PRE_FASTEST, ASTCENC_FLG_DECOMPRESS_ONLY, &cfg) != ASTCENC_SUCCESS ||
        astcenc_context_alloc(&cfg, 1, &ctx.ctx, nullptr) != ASTCENC_SUCCESS) { error = "decode_astc_reference: astcenc refuses the configuration"; return false; }
    out.width = width; out.height = height; out.format = PixelFormat::RGBA8; out.srgb = srgb;
    out.pixels.assign(static_cast<std::size_t>(width) * height * 4, 0);
    void* slice = out.pixels.data();
    astcenc_image image{width, height, 1, ASTCENC_TYPE_U8, &slice};
    const astcenc_swizzle swizzle{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    if (const astcenc_error e = astcenc_decompress_image(ctx.ctx, bytes.data(), bytes.size(), &image, &swizzle, 0); e != ASTCENC_SUCCESS) { error = std::string("decode_astc_reference: ") + astcenc_get_error_string(e); return false; }
    return true;
}

bool valid_blocks(rhi::Format format, std::span<const std::uint8_t> blocks, std::vector<std::uint8_t>& valid) {
    astcenc_config cfg{};
    Context ctx;
    if (!rhi::format_is_astc(format) || astcenc_config_init(ASTCENC_PRF_LDR, rhi::format_block_width(format), rhi::format_block_height(format), 1, ASTCENC_PRE_FASTEST, ASTCENC_FLG_DECOMPRESS_ONLY, &cfg) != ASTCENC_SUCCESS ||
        astcenc_context_alloc(&cfg, 1, &ctx.ctx, nullptr) != ASTCENC_SUCCESS) return false;
    valid.assign(blocks.size() / 16, 0);
    for (std::size_t i = 0; i < valid.size(); ++i) {
        astcenc_block_info info{};
        valid[i] = astcenc_get_block_info(ctx.ctx, blocks.data() + i * 16, &info) == ASTCENC_SUCCESS && !info.is_error_block && !info.is_hdr_block ? 1 : 0;
    }
    return true;
}

constexpr AstcEncoder kEncoder{&encode, &decode_reference, &valid_blocks};
// registered when the archive is linked whole (jage_link_whole_archives)
[[maybe_unused]] const bool kRegistered = (register_astc_encoder(&kEncoder), true);

}  // namespace
}  // namespace jage::assets
