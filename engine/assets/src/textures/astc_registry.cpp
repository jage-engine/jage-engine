// The ASTC encoder is a library of its own (jage_assets_astc) that only editor and bake binaries link; it registers itself here.
#include <atomic>

#include "jage/assets/texture.hpp"

namespace jage::assets {
namespace {
std::atomic<const AstcEncoder*> g_encoder{nullptr};
}  // namespace

void register_astc_encoder(const AstcEncoder* encoder) noexcept { g_encoder.store(encoder, std::memory_order_release); }

bool astc_encoder_available() noexcept { return g_encoder.load(std::memory_order_acquire) != nullptr; }

bool encode_astc(const Image& src, TextureRole role, rhi::Format format, int quality, std::vector<std::uint8_t>& out, std::string& error) {
    if (const AstcEncoder* e = g_encoder.load(std::memory_order_acquire)) return e->encode(src, role, format, quality, out, error);
    error = "encode_astc: " + std::string(rhi::format_name(format)) + " needs the ASTC encoder, which only editor and bake binaries carry; derive on one of them";
    return false;
}

bool decode_astc_reference(rhi::Format format, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> bytes, Image& out, std::string& error) {
    if (const AstcEncoder* e = g_encoder.load(std::memory_order_acquire)) return e->decode_reference(format, width, height, bytes, out, error);
    error = "decode_astc_reference: this binary has no astcenc";
    return false;
}

bool astc_reference_valid_blocks(rhi::Format format, std::span<const std::uint8_t> blocks, std::vector<std::uint8_t>& valid) {
    const AstcEncoder* e = g_encoder.load(std::memory_order_acquire);
    return e != nullptr && e->valid_blocks(format, blocks, valid);
}

}  // namespace jage::assets
