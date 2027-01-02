#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "jage_texture_keys.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {

// JAGE's format table: the desktop and low profiles decode BC, mobile-astc ASTC and mobile-etc2 ETC2 and EAC (manual chapter 10, the ASTC and ETC2 entries).
namespace {
using F = rhi::Format;
using R = TextureRole;
constexpr TextureFormatRule kFormatTable[] = {
    // profile, role: Normal, High, Low, Low opaque, uncompressed, floating-point source, cap
    {"desktop", R::Color, F::BC7Srgb, F::BC7Srgb, F::BC7Srgb, F::BC1Srgb, F::RGBA8Srgb, F::BC6HFloat, 0},
    {"desktop", R::Emissive, F::BC7Srgb, F::BC7Srgb, F::BC7Srgb, F::BC1Srgb, F::RGBA8Srgb, F::BC6HFloat, 0},
    {"desktop", R::Normal, F::BC5Unorm, F::BC5Unorm, F::BC5Unorm, F::BC5Unorm, F::RGBA8Unorm, F::BC6HFloat, 0},
    {"desktop", R::Roughness, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::RGBA8Unorm, F::BC6HFloat, 0},
    {"desktop", R::Metallic, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::RGBA8Unorm, F::BC6HFloat, 0},
    {"desktop", R::Height, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::RGBA8Unorm, F::BC6HFloat, 0},
    {"desktop", R::Mask, F::BC7Unorm, F::BC7Unorm, F::BC7Unorm, F::BC7Unorm, F::RGBA8Unorm, F::BC6HFloat, 0},
    {"desktop", R::Data, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA16Float, 0},
    {"low", R::Color, F::BC7Srgb, F::BC7Srgb, F::BC7Srgb, F::BC1Srgb, F::RGBA8Srgb, F::BC6HFloat, 2048},
    {"low", R::Emissive, F::BC7Srgb, F::BC7Srgb, F::BC7Srgb, F::BC1Srgb, F::RGBA8Srgb, F::BC6HFloat, 2048},
    {"low", R::Normal, F::BC5Unorm, F::BC5Unorm, F::BC5Unorm, F::BC5Unorm, F::RGBA8Unorm, F::BC6HFloat, 2048},
    {"low", R::Roughness, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::RGBA8Unorm, F::BC6HFloat, 2048},
    {"low", R::Metallic, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::RGBA8Unorm, F::BC6HFloat, 2048},
    {"low", R::Height, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::BC4Unorm, F::RGBA8Unorm, F::BC6HFloat, 2048},
    {"low", R::Mask, F::BC7Unorm, F::BC7Unorm, F::BC7Unorm, F::BC7Unorm, F::RGBA8Unorm, F::BC6HFloat, 2048},
    {"low", R::Data, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    // phones sample ASTC LDR and no BC; floating-point sources stay RGBA16F, which every GPU samples (ASTC HDR is not on every phone)
    {"mobile-astc", R::Color, F::ASTC6x6Srgb, F::ASTC4x4Srgb, F::ASTC6x6Srgb, F::ASTC8x8Srgb, F::RGBA8Srgb, F::RGBA16Float, 2048},
    {"mobile-astc", R::Emissive, F::ASTC6x6Srgb, F::ASTC4x4Srgb, F::ASTC6x6Srgb, F::ASTC8x8Srgb, F::RGBA8Srgb, F::RGBA16Float, 2048},
    {"mobile-astc", R::Normal, F::ASTC5x5Unorm, F::ASTC4x4Unorm, F::ASTC6x6Unorm, F::ASTC6x6Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    {"mobile-astc", R::Roughness, F::ASTC6x6Unorm, F::ASTC4x4Unorm, F::ASTC8x8Unorm, F::ASTC8x8Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    {"mobile-astc", R::Metallic, F::ASTC6x6Unorm, F::ASTC4x4Unorm, F::ASTC8x8Unorm, F::ASTC8x8Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    {"mobile-astc", R::Height, F::ASTC5x5Unorm, F::ASTC4x4Unorm, F::ASTC6x6Unorm, F::ASTC6x6Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    {"mobile-astc", R::Mask, F::ASTC4x4Unorm, F::ASTC4x4Unorm, F::ASTC6x6Unorm, F::ASTC6x6Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    {"mobile-astc", R::Data, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    // phones without ASTC: every OpenGL ES 3.0 device samples ETC2 and EAC; an opaque colour or mask image takes the RGB form
    {"mobile-etc2", R::Color, F::Etc2Rgba8Srgb, F::Etc2Rgba8Srgb, F::Etc2Rgba8Srgb, F::Etc2Rgb8Srgb, F::RGBA8Srgb, F::RGBA16Float, 2048},
    {"mobile-etc2", R::Emissive, F::Etc2Rgba8Srgb, F::Etc2Rgba8Srgb, F::Etc2Rgba8Srgb, F::Etc2Rgb8Srgb, F::RGBA8Srgb, F::RGBA16Float, 2048},
    {"mobile-etc2", R::Normal, F::EacRg11Unorm, F::EacRg11Unorm, F::EacRg11Unorm, F::EacRg11Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    {"mobile-etc2", R::Roughness, F::EacR11Unorm, F::EacR11Unorm, F::EacR11Unorm, F::EacR11Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    {"mobile-etc2", R::Metallic, F::EacR11Unorm, F::EacR11Unorm, F::EacR11Unorm, F::EacR11Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    {"mobile-etc2", R::Height, F::EacR11Unorm, F::EacR11Unorm, F::EacR11Unorm, F::EacR11Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    {"mobile-etc2", R::Mask, F::Etc2Rgba8Unorm, F::Etc2Rgba8Unorm, F::Etc2Rgba8Unorm, F::Etc2Rgb8Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
    {"mobile-etc2", R::Data, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA8Unorm, F::RGBA16Float, 2048},
};
constexpr std::string_view kProfiles[] = {"desktop", "mobile-astc", "mobile-etc2", "low"};
// import settings: "mobile" applies to both mobile profiles, a profile's own name over it
constexpr std::string_view kSettingProfiles[] = {"desktop", "mobile", "mobile-astc", "mobile-etc2", "low"};

rhi::Format mobile_linear(rhi::Format f) noexcept {
    switch (f) {
        case F::ASTC4x4Srgb: return F::ASTC4x4Unorm;
        case F::ASTC5x5Srgb: return F::ASTC5x5Unorm;
        case F::ASTC6x6Srgb: return F::ASTC6x6Unorm;
        case F::ASTC8x8Srgb: return F::ASTC8x8Unorm;
        case F::Etc2Rgb8Srgb: return F::Etc2Rgb8Unorm;
        case F::Etc2Rgba8Srgb: return F::Etc2Rgba8Unorm;
        default: return f;
    }
}
}  // namespace

std::span<const TextureFormatRule> texture_format_table() noexcept { return kFormatTable; }

const TextureFormatRule& texture_format_rule(std::string_view profile, TextureRole role) noexcept {
    const bool known = std::find(std::begin(kProfiles), std::end(kProfiles), profile) != std::end(kProfiles);
    for (const TextureFormatRule& r : kFormatTable) if (r.profile == (known ? profile : "desktop") && r.role == role) return r;
    return kFormatTable[0];
}

bool texture_target_reads_opacity(std::string_view profile, TextureRole role, TextureCompression compression) noexcept {
    if (role == TextureRole::Data || compression == TextureCompression::None) return false;
    const TextureFormatRule& r = texture_format_rule(profile, role);
    return compression == TextureCompression::Low || (rhi::format_is_etc2(r.format) && r.format != r.low_opaque);
}

rhi::Format linear_colour_format(rhi::Format format) noexcept {
    if (format == F::RGBA8Srgb) return F::RGBA8Unorm;
    if (format == F::BC7Srgb) return F::BC7Unorm;
    return mobile_linear(format);
}

rhi::Format unorm16_format_for_channels(std::uint8_t channels) noexcept {
    if (channels == 1) return rhi::Format::R16Unorm;
    if (channels == 2) return rhi::Format::RG16Unorm;
    return rhi::Format::RGBA16Unorm;
}

TextureTarget default_target(TextureRole role, PixelFormat source, std::string_view profile, std::uint8_t) noexcept {
    const TextureFormatRule& r = texture_format_rule(profile, role);
    TextureTarget t;
    if (role == TextureRole::Data) t.format = source == PixelFormat::RGBA8 ? r.uncompressed : source == PixelFormat::RGBA16 ? rhi::Format::RGBA16Unorm : rhi::Format::RGBA16Float;  // data stays uncompressed, all channels kept
    else t.format = source == PixelFormat::RGBA32F ? r.hdr : r.format;
    t.max_size = r.max_size;
    return t;
}

bool image_is_opaque(const Image& img) noexcept {
    const std::size_t bpp = img.bytes_per_pixel(), n = static_cast<std::size_t>(img.width) * img.height;
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint8_t* p = img.pixels.data() + i * bpp;
        if (img.format == PixelFormat::RGBA8 && p[3] != 255) return false;
        if (img.format == PixelFormat::RGBA16) { std::uint16_t a; std::memcpy(&a, p + 6, 2); if (a != 65535) return false; }
        if (img.format == PixelFormat::RGBA32F) { float a; std::memcpy(&a, p + 12, 4); if (a != 1.0f) return false; }
    }
    return true;
}

rhi::Format texture_precision_format(PixelFormat source, TextureRole role, bool srgb, TextureCompression compression, rhi::Format format, std::uint8_t channels, bool rgb_normal) noexcept {
    if (source != PixelFormat::RGBA16 || srgb) return format;
    if (compression != TextureCompression::None && role != TextureRole::Height && role != TextureRole::Data) return format;
    if (role == TextureRole::Height) return channels == 1 ? rhi::Format::R16Unorm : rhi::Format::RGBA16Unorm;
    if (role == TextureRole::Normal) return rgb_normal ? rhi::Format::RGBA16Unorm : rhi::Format::RG16Unorm;
    return rhi::Format::RGBA16Unorm;
}

TextureTarget texture_target_for_metadata(PixelFormat source, bool is_opaque, TextureRole role, std::string_view profile, const TextureFormatSettings& format, const MipSettings& mips, std::uint8_t channels, bool srgb) noexcept {
    const TextureFormatRule& r = texture_format_rule(profile, role);
    const TexturePlatformSettings p = format.for_profile(profile);
    TextureTarget t = default_target(role, source, profile, channels);
    if (role != TextureRole::Data) {
        if (p.compression == TextureCompression::None) t.format = source == PixelFormat::RGBA32F ? rhi::Format::RGBA16Float : r.uncompressed;
        else if (source != PixelFormat::RGBA32F && p.compression == TextureCompression::High) t.format = r.high;
        else if (source != PixelFormat::RGBA32F && p.compression == TextureCompression::Low) t.format = is_opaque ? r.low_opaque : r.low;
        if (is_opaque && t.format == r.format && r.format != r.low_opaque && rhi::format_is_etc2(r.format)) t.format = r.low_opaque;
        // an ASTC or ETC2 row reads the image's colour space: a colour texture imported linear takes the linear twin
        if (!srgb) t.format = mobile_linear(t.format);
    }
    t.quality = p.compression == TextureCompression::High ? 2 : p.compression == TextureCompression::Low ? 0 : 1;
    t.max_size = r.max_size == 0 ? p.max_size : p.max_size == 0 ? r.max_size : std::min(r.max_size, p.max_size);
    t.mips = mips;
    return t;
}

TextureTarget texture_target(const Image& img, TextureRole role, std::string_view profile, const TextureFormatSettings& format, const MipSettings& mips) noexcept {
    const TexturePlatformSettings p = format.for_profile(profile);
    const bool is_opaque = (texture_target_reads_opacity(profile, role, p.compression) && img.format != PixelFormat::RGBA32F) ? image_is_opaque(img) : true;
    return texture_target_for_metadata(img.format, is_opaque, role, profile, format, mips, img.channels, img.srgb);
}

bool parse_texture_compression(std::string_view name, TextureCompression& out) noexcept {
    if (name == "normal") out = TextureCompression::Normal;
    else if (name == "none") out = TextureCompression::None;
    else if (name == "high") out = TextureCompression::High;
    else if (name == "low") out = TextureCompression::Low;
    else return false;
    return true;
}

std::string_view texture_compression_name(TextureCompression c) noexcept {
    switch (c) {
        case TextureCompression::None: return "none";
        case TextureCompression::High: return "high";
        case TextureCompression::Low: return "low";
        default: return "normal";
    }
}

TexturePlatformSettings TextureFormatSettings::for_profile(std::string_view profile) const {
    for (const auto& [name, s] : profiles) if (name == profile) return s;
    if (profile.starts_with("mobile-")) for (const auto& [name, s] : profiles) if (name == "mobile") return s;
    return all;
}

namespace {
bool parse_platform(const core::json::Value& v, TexturePlatformSettings& out, const std::string& where, std::string& error) {
    using core::json::Type;
    if (const core::json::Value* m = v.find(texture_keys::max_size)) {
        if (!texture_keys::whole_number(*m, 16384, out.max_size)) { error = where + "max_size must be an integer 0..16384"; return false; }
    }
    if (const core::json::Value* c = v.find(texture_keys::compression)) {
        if (c->type() != Type::String || !parse_texture_compression(c->as_string(), out.compression)) { error = where + "compression must be none, low, normal or high"; return false; }
    }
    return true;
}
core::json::Object platform_json(const TexturePlatformSettings& s) {
    core::json::Object o;
    if (s.max_size != 0) o.emplace_back("max_size", core::json::Value(static_cast<std::int64_t>(s.max_size)));
    if (s.compression != TextureCompression::Normal) o.emplace_back("compression", core::json::Value(std::string(texture_compression_name(s.compression))));
    return o;
}
}  // namespace

bool parse_format_settings(const core::json::Value& v, TextureFormatSettings& out, std::string& error) {
    using core::json::Type;
    if (v.type() != Type::Object) return true;
    if (!parse_platform(v, out.all, "", error)) return false;
    if (const core::json::Value* ps = v.find(texture_keys::platforms)) {
        if (ps->type() != Type::Object) { error = "platforms must be an object of profiles"; return false; }
        for (const auto& [name, pv] : ps->as_object()) {
            if (std::find(std::begin(kSettingProfiles), std::end(kSettingProfiles), name) == std::end(kSettingProfiles)) { error = "platforms: unknown profile " + name + " (desktop, mobile, mobile-astc, mobile-etc2, low)"; return false; }
            if (pv.type() != Type::Object) { error = "platforms." + name + " must be an object"; return false; }
            TexturePlatformSettings s = out.all;
            if (!parse_platform(pv, s, "platforms." + name + ".", error)) return false;
            std::erase_if(out.profiles, [&](const auto& kv) { return kv.first == name; });
            out.profiles.emplace_back(name, s);
        }
        std::sort(out.profiles.begin(), out.profiles.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    }
    return true;
}

void write_format_settings(const TextureFormatSettings& s, core::json::Object& o) {
    std::erase_if(o, [](const auto& kv) { return kv.first == "max_size" || kv.first == "compression" || kv.first == "platforms"; });
    for (auto& kv : platform_json(s.all)) o.push_back(std::move(kv));
    core::json::Object ps;
    for (const auto& [name, p] : s.profiles) {
        if (p == s.all) continue;
        core::json::Object po = platform_json(p);
        // a profile's value back at the default overrides a base value
        if (p.max_size == 0 && s.all.max_size != 0) po.emplace_back("max_size", core::json::Value(std::int64_t{0}));
        if (p.compression == TextureCompression::Normal && s.all.compression != TextureCompression::Normal) po.emplace_back("compression", core::json::Value(std::string("normal")));
        ps.emplace_back(name, core::json::Value(std::move(po)));
    }
    if (!ps.empty()) o.emplace_back("platforms", core::json::Value(std::move(ps)));
}

namespace {
const std::array<double, 256>& srgb8_table() {
    static const std::array<double, 256> t = [] {
        std::array<double, 256> v{};
        for (std::size_t c = 0; c < v.size(); ++c) v[c] = static_cast<double>(srgb_to_linear(static_cast<float>(c) / 255.0f));
        return v;
    }();
    return t;
}
}  // namespace

void texture_mean_rgba8(std::span<const std::uint8_t> rgba, bool srgb, float (&out)[4]) {
    const std::array<double, 256>& srgb8 = srgb8_table();
    const std::size_t n = rgba.size() / 4;
    double sum[4] = {0, 0, 0, 0};
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t c = 0; c < 4; ++c) sum[c] += srgb && c < 3 ? srgb8[rgba[i * 4 + c]] : static_cast<double>(rgba[i * 4 + c]) / 255.0;
    for (std::size_t c = 0; c < 4; ++c) out[c] = n == 0 ? 1.0f : static_cast<float>(sum[c] / static_cast<double>(n));
}

void texture_mean(std::span<const Image> tops, float (&out)[4]) {
    const std::array<double, 256>& srgb8 = srgb8_table();
    double sum[4] = {0, 0, 0, 0};
    std::uint64_t texels = 0;
    for (const Image& img : tops) {
        const std::size_t n = static_cast<std::size_t>(img.width) * img.height;
        if (n == 0 || img.pixels.size() < n * img.bytes_per_pixel()) continue;
        for (std::size_t i = 0; i < n; ++i) {
            for (std::size_t c = 0; c < 4; ++c) {
                const bool decode = img.srgb && c < 3;
                double v = 0;
                if (img.format == PixelFormat::RGBA8) {
                    const std::uint8_t q = img.pixels[i * 4 + c];
                    v = decode ? srgb8[q] : static_cast<double>(q) / 255.0;
                } else if (img.format == PixelFormat::RGBA16) {
                    std::uint16_t q = 0;
                    std::memcpy(&q, img.pixels.data() + (i * 4 + c) * 2, 2);
                    const float f = static_cast<float>(q) / 65535.0f;
                    v = static_cast<double>(decode ? srgb_to_linear(f) : f);
                } else {
                    float f = 0;
                    std::memcpy(&f, img.pixels.data() + (i * 4 + c) * 4, 4);
                    if (!std::isfinite(f)) f = 0;
                    v = static_cast<double>(decode ? srgb_to_linear(f) : f);
                }
                sum[c] += std::isfinite(v) ? v : 0.0;
            }
        }
        texels += n;
    }
    for (std::size_t c = 0; c < 4; ++c) out[c] = texels == 0 ? 1.0f : static_cast<float>(sum[c] / static_cast<double>(texels));
}

std::vector<std::uint8_t> serialize_texture(const TextureBlob& blob) {
    std::vector<std::uint8_t> out(reinterpret_cast<const std::uint8_t*>("JAGETEX3"), reinterpret_cast<const std::uint8_t*>("JAGETEX3") + 8);
    auto u32 = [&](std::uint32_t v) { const auto* p = reinterpret_cast<const std::uint8_t*>(&v); out.insert(out.end(), p, p + 4); };
    u32(static_cast<std::uint32_t>(blob.format)); u32(blob.width); u32(blob.height); u32(blob.srgb ? 1u : 0u); u32(blob.faces); u32(static_cast<std::uint32_t>(blob.mips.size()));
    u32(blob.has_mean ? 1u : 0u);
    for (const float m : blob.mean) { std::uint32_t bits = 0; std::memcpy(&bits, &m, 4); u32(blob.has_mean ? bits : 0x3F800000u); }
    for (const TextureMip& m : blob.mips) { u32(m.width); u32(m.height); u32(static_cast<std::uint32_t>(m.bytes.size())); }
    for (const TextureMip& m : blob.mips) out.insert(out.end(), m.bytes.begin(), m.bytes.end());
    return out;
}

bool texture_faces_valid(std::uint32_t faces, std::size_t mips) noexcept { return (faces == 1 || faces == 6) && mips <= std::size_t{16} * faces && mips % faces == 0; }

bool texture_mip_valid(rhi::Format format, std::uint32_t width, std::uint32_t height, std::uint64_t bytes) noexcept {
    if (width == 0 || height == 0 || width > kMaxImageSide || height > kMaxImageSide) return false;
    const std::uint32_t bw = rhi::format_block_width(format), bh = rhi::format_block_height(format);
    const std::uint64_t blocks = std::uint64_t{(width + bw - 1) / bw} * ((height + bh - 1) / bh);
    const std::uint64_t unit = rhi::format_bytes_per_block(format);
    return unit > 0 && bytes >= blocks * unit;
}

bool deserialize_texture(std::span<const std::uint8_t> b, TextureBlob& out) {
    // JAGETEX3: format, width, height, srgb, faces, mips, the mean's flag and the mean
    if (b.size() < 52 || std::memcmp(b.data(), "JAGETEX3", 8) != 0) return false;
    std::uint32_t v[6], flag = 0;
    float mean[4];
    std::memcpy(v, b.data() + 8, 24);
    std::memcpy(&flag, b.data() + 32, 4);
    std::memcpy(mean, b.data() + 36, 16);
    if (flag > 1u) return false;
    for (const float m : mean) if (!std::isfinite(m)) return false;
    out.has_mean = flag == 1u;
    for (int i = 0; i < 4; ++i) out.mean[i] = out.has_mean ? mean[i] : 1.0f;
    // a format the device can hold and sides the image decoders produce; every mip carries the bytes its format and size need
    if (v[0] == static_cast<std::uint32_t>(rhi::Format::Unknown) || v[0] >= static_cast<std::uint32_t>(rhi::Format::Count) || rhi::format_is_depth(static_cast<rhi::Format>(v[0])) || v[1] > kMaxImageSide || v[2] > kMaxImageSide) return false;
    out.format = static_cast<rhi::Format>(v[0]); out.width = v[1]; out.height = v[2]; out.srgb = v[3] != 0;
    out.faces = v[4];
    const std::uint32_t n = v[5];
    out.header_bytes = 52;
    std::size_t p = out.header_bytes;
    if (!texture_faces_valid(out.faces, n) || b.size() < p + static_cast<std::size_t>(n) * 12) return false;
    std::uint32_t sizes[16 * 6];
    std::size_t total = 0;
    out.mips.resize(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        std::uint32_t h[3];
        std::memcpy(h, b.data() + p, 12);
        p += 12;
        if (!texture_mip_valid(out.format, h[0], h[1], h[2])) { out.mips.clear(); return false; }
        out.mips[i].width = h[0]; out.mips[i].height = h[1]; sizes[i] = h[2]; total += h[2];
    }
    if (total > b.size() - p) { out.mips.clear(); return false; }
    for (std::uint32_t i = 0; i < n; ++i) { out.mips[i].bytes.assign(b.begin() + static_cast<std::ptrdiff_t>(p), b.begin() + static_cast<std::ptrdiff_t>(p + sizes[i])); p += sizes[i]; }
    return true;
}

namespace {
// Fetches a 4x4 block of RGBA8 (clamped at the edges).
void block_rgba8(const Image& img, std::uint32_t bx, std::uint32_t by, std::uint8_t* out) {
    for (std::uint32_t y = 0; y < 4; ++y) for (std::uint32_t x = 0; x < 4; ++x) {
        const std::uint32_t sx = std::min(img.width - 1, bx * 4 + x), sy = std::min(img.height - 1, by * 4 + y);
        std::memcpy(out + (y * 4 + x) * 4, img.pixels.data() + (static_cast<std::size_t>(sy) * img.width + sx) * 4, 4);
    }
}
}  // namespace

bool encode_texture(const Image& src, TextureRole role, rhi::Format format, int quality, std::vector<std::uint8_t>& out, std::string& error) {
    const bool compressed = rhi::format_is_compressed(format);
    if (!compressed) {
        Image conv;
        const Image* img = &src;
        if (format == rhi::Format::RGBA8Unorm || format == rhi::Format::RGBA8Srgb) { if (src.format != PixelFormat::RGBA8) { convert(src, PixelFormat::RGBA8, conv); img = &conv; } out = img->pixels; return true; }
        if (format == rhi::Format::R16Unorm || format == rhi::Format::RG16Unorm || format == rhi::Format::RGBA16Unorm) {
            if (src.format != PixelFormat::RGBA16) { convert(src, PixelFormat::RGBA16, conv); img = &conv; }
            if (format == rhi::Format::RGBA16Unorm) { out = img->pixels; return true; }
            const std::size_t ch = format == rhi::Format::R16Unorm ? 1 : 2;
            const std::size_t texels = static_cast<std::size_t>(img->width) * img->height;
            out.resize(texels * ch * 2);
            for (std::size_t i = 0; i < texels; ++i) std::memcpy(out.data() + i * ch * 2, img->pixels.data() + i * 8, ch * 2);
            return true;
        }
        if (format == rhi::Format::RGBA32Float) { if (src.format != PixelFormat::RGBA32F) { convert(src, PixelFormat::RGBA32F, conv); img = &conv; } out = img->pixels; return true; }
        if (format == rhi::Format::RGBA16Float) {
            if (src.format != PixelFormat::RGBA32F) { convert(src, PixelFormat::RGBA32F, conv); img = &conv; }
            const auto* f = reinterpret_cast<const float*>(img->pixels.data());
            out.resize(img->pixels.size() / 2);
            for (std::size_t i = 0; i < img->pixels.size() / 4; ++i) {
                // half conversion as in bc.cpp
                std::uint32_t x; std::memcpy(&x, f + i, 4);
                const std::uint32_t sign = (x >> 16) & 0x8000u; const int exp = static_cast<int>((x >> 23) & 0xFF) - 127 + 15; std::uint32_t mant = x & 0x7FFFFFu; std::uint16_t h;
                if (exp <= 0) { if (exp < -10) h = static_cast<std::uint16_t>(sign); else { mant |= 0x800000u; h = static_cast<std::uint16_t>(sign | (mant >> (14 - exp))); } }
                else if (exp >= 31) h = static_cast<std::uint16_t>(sign | 0x7C00u);
                else h = static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10) | (mant >> 13));
                std::memcpy(out.data() + i * 2, &h, 2);
            }
            return true;
        }
        error = "encode_texture: unsupported uncompressed format";
        return false;
    }
    if (rhi::format_is_astc(format)) {
        Image rgba8;
        if (src.format != PixelFormat::RGBA8) convert(src, PixelFormat::RGBA8, rgba8);
        return encode_astc(src.format == PixelFormat::RGBA8 ? src : rgba8, role, format, quality, out, error);
    }
    const std::uint32_t bw = (src.width + 3) / 4, bh = (src.height + 3) / 4;
    const std::uint32_t block_bytes = rhi::format_bytes_per_block(format);
    const bool known = format == rhi::Format::BC1Srgb || format == rhi::Format::BC3Srgb || format == rhi::Format::BC4Unorm ||
                       format == rhi::Format::BC5Unorm || format == rhi::Format::BC7Srgb || format == rhi::Format::BC7Unorm ||
                       format == rhi::Format::BC6HFloat || rhi::format_is_etc2(format);
    if (!known) {
        error = "encode_texture: unsupported block format";
        return false;
    }
    out.assign(static_cast<std::size_t>(bw) * bh * block_bytes, 0);
    const bool parallel = jobs::started() && jobs::worker_count() > 1 && bh >= 4 && static_cast<std::size_t>(bw) * bh >= 64;
    auto run_rows = [&](auto&& fn) {
        if (!parallel) {
            fn(0, bh);
            return;
        }
        jobs::Counter done;
        jobs::ParallelForDesc pf;
        pf.name = "encode-texture";
        pf.subsystem = "assets";
        pf.count = bh;
        pf.batch = 0;
        pf.signal = &done;
        pf.fn = fn;
        jobs::parallel_for(std::move(pf));
        jobs::wait(done);
    };
    if (format == rhi::Format::BC6HFloat) {
        Image f32;
        const Image* img = &src;
        if (src.format != PixelFormat::RGBA32F) { convert(src, PixelFormat::RGBA32F, f32); img = &f32; }
        run_rows([&](std::size_t begin, std::size_t end) {
            for (std::size_t by = begin; by < end; ++by, note_derivation_work()) for (std::uint32_t bx = 0; bx < bw; ++bx) {
                float rgb[48];
                for (std::uint32_t y = 0; y < 4; ++y) for (std::uint32_t x = 0; x < 4; ++x) {
                    const std::uint32_t sx = std::min(img->width - 1, bx * 4 + x), sy = std::min(img->height - 1, static_cast<std::uint32_t>(by) * 4 + y);
                    const float* p = reinterpret_cast<const float*>(img->pixels.data()) + (static_cast<std::size_t>(sy) * img->width + sx) * 4;
                    rgb[(y * 4 + x) * 3] = p[0]; rgb[(y * 4 + x) * 3 + 1] = p[1]; rgb[(y * 4 + x) * 3 + 2] = p[2];
                }
                encode_bc6h_block(rgb, out.data() + (by * bw + bx) * 16);
            }
        });
        return true;
    }
    Image rgba8;
    const Image* img = &src;
    if (src.format != PixelFormat::RGBA8) { convert(src, PixelFormat::RGBA8, rgba8); img = &rgba8; }
    run_rows([&](std::size_t begin, std::size_t end) {
        for (std::size_t by = begin; by < end; ++by, note_derivation_work()) for (std::uint32_t bx = 0; bx < bw; ++bx) {
            std::uint8_t blk[64];
            block_rgba8(*img, bx, static_cast<std::uint32_t>(by), blk);
            std::uint8_t* dst = out.data() + (by * bw + bx) * block_bytes;
            switch (format) {
                case rhi::Format::BC1Srgb: encode_bc1_block(blk, dst, quality); break;
                case rhi::Format::BC3Srgb: { std::uint8_t a[16]; for (int i = 0; i < 16; ++i) a[i] = blk[i * 4 + 3]; encode_bc4_block(a, dst); encode_bc1_block(blk, dst + 8, quality); break; }
                case rhi::Format::BC4Unorm: { std::uint8_t r[16]; for (int i = 0; i < 16; ++i) r[i] = blk[i * 4]; encode_bc4_block(r, dst); break; }
                case rhi::Format::BC5Unorm: { std::uint8_t r[16], g[16]; for (int i = 0; i < 16; ++i) { r[i] = blk[i * 4]; g[i] = blk[i * 4 + 1]; } encode_bc4_block(r, dst); encode_bc4_block(g, dst + 8); break; }
                case rhi::Format::BC7Srgb: case rhi::Format::BC7Unorm: encode_bc7_block(blk, dst, quality); break;
                case rhi::Format::Etc2Rgb8Srgb: case rhi::Format::Etc2Rgb8Unorm: encode_etc2_rgb_block(blk, dst, quality); break;
                case rhi::Format::Etc2Rgba8Srgb: case rhi::Format::Etc2Rgba8Unorm: encode_etc2_rgba_block(blk, dst, quality); break;
                case rhi::Format::EacR11Unorm: { std::uint8_t r[16]; for (int i = 0; i < 16; ++i) r[i] = blk[i * 4]; encode_eac_r11_block(r, dst, quality); break; }
                case rhi::Format::EacRg11Unorm: { std::uint8_t r[16], g[16]; for (int i = 0; i < 16; ++i) { r[i] = blk[i * 4]; g[i] = blk[i * 4 + 1]; } encode_eac_r11_block(r, dst, quality); encode_eac_r11_block(g, dst + 8, quality); break; }
                default: break;
            }
        }
    });
    return true;
}

bool encode_bc4_sentinel(const Image& src, std::vector<std::uint8_t>& out, std::string& error) {
    if (src.width == 0 || src.height == 0) { error = "empty image"; return false; }
    Image rgba8;
    const Image* img = &src;
    if (src.format != PixelFormat::RGBA8) { convert(src, PixelFormat::RGBA8, rgba8); img = &rgba8; }
    const std::uint32_t bw = (img->width + 3) / 4, bh = (img->height + 3) / 4;
    out.assign(static_cast<std::size_t>(bw) * bh * 8, 0);
    const auto encode_rows = [&](std::size_t begin, std::size_t end) {
        for (std::size_t by = begin; by < end; ++by, note_derivation_work()) for (std::uint32_t bx = 0; bx < bw; ++bx) {
            std::uint8_t blk[64];
            block_rgba8(*img, bx, static_cast<std::uint32_t>(by), blk);
            std::uint8_t r[16];
            for (int i = 0; i < 16; ++i) r[i] = blk[i * 4];
            encode_bc4_sentinel_block(r, out.data() + (by * bw + bx) * 8);
        }
    };
    const bool parallel = jobs::started() && jobs::worker_count() > 1 && bh >= 4 && static_cast<std::size_t>(bw) * bh >= 64;
    if (!parallel) {
        encode_rows(0, bh);
    } else {
        jobs::Counter done;
        jobs::ParallelForDesc pf;
        pf.name = "encode-bc4-sentinel";
        pf.subsystem = "assets";
        pf.count = bh;
        pf.batch = 0;
        pf.signal = &done;
        pf.fn = encode_rows;
        jobs::parallel_for(std::move(pf));
        jobs::wait(done);
    }
    return true;
}

float channel_span(const TextureBlob& blob, std::size_t channel) {
    if (blob.mips.empty() || channel > 3 || !texture_format_decodable(blob.format)) return 1;
    std::size_t level = 0;
    while (level + 1 < blob.mips.size() && std::max(blob.mips[level].width, blob.mips[level].height) > 64) ++level;
    Image texels;
    std::string error;
    if (!decode_texture(blob.format, blob.mips[level].width, blob.mips[level].height, blob.mips[level].bytes, texels, error)) return 1;
    const std::size_t step = texels.bytes_per_pixel();
    float low = 1, high = 0;
    for (std::size_t p = 0; p + step <= texels.pixels.size(); p += step) {
        float v = 0;
        std::uint16_t word = 0;
        if (texels.format == PixelFormat::RGBA8) v = static_cast<float>(texels.pixels[p + channel]) / 255.0f;
        else if (texels.format == PixelFormat::RGBA16) { std::memcpy(&word, texels.pixels.data() + p + channel * 2, 2); v = static_cast<float>(word) / 65535.0f; }
        else std::memcpy(&v, texels.pixels.data() + p + channel * 4, 4);
        if (!(v >= 0 && v <= 1)) return 1;
        low = std::min(low, v);
        high = std::max(high, v);
    }
    return high >= low ? high - low : 1.0f;
}

bool texture_format_decodable(rhi::Format format) noexcept {
    if (rhi::format_is_astc(format) || rhi::format_is_etc2(format)) return true;
    switch (format) {
        case rhi::Format::RGBA8Unorm: case rhi::Format::RGBA8Srgb: case rhi::Format::R16Unorm: case rhi::Format::RG16Unorm: case rhi::Format::RGBA16Unorm:
        case rhi::Format::RGBA16Float: case rhi::Format::RGBA32Float: case rhi::Format::BC1Srgb: case rhi::Format::BC3Srgb: case rhi::Format::BC4Unorm:
        case rhi::Format::BC5Unorm: case rhi::Format::BC7Srgb: case rhi::Format::BC7Unorm: case rhi::Format::BC6HFloat: return true;
        default: return false;
    }
}

bool decode_texture(rhi::Format format, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> bytes, Image& out, std::string& error) {
    out.width = width; out.height = height; out.channels = 4; out.srgb = false;
    if (!rhi::format_is_compressed(format)) {
        const std::size_t texels = static_cast<std::size_t>(width) * height;
        const std::size_t need = texels * rhi::format_bytes_per_block(format);
        if (bytes.size() < need) { error = "decode_texture: too few bytes"; return false; }
        if (format == rhi::Format::RGBA8Unorm || format == rhi::Format::RGBA8Srgb) { out.format = PixelFormat::RGBA8; out.channels = 4; out.pixels.assign(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(need)); out.srgb = format == rhi::Format::RGBA8Srgb; return true; }
        if (format == rhi::Format::R16Unorm || format == rhi::Format::RG16Unorm || format == rhi::Format::RGBA16Unorm) {
            out.format = PixelFormat::RGBA16;
            out.channels = format == rhi::Format::R16Unorm ? 1 : format == rhi::Format::RG16Unorm ? 2 : 4;
            if (format == rhi::Format::RGBA16Unorm) { out.pixels.assign(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(need)); return true; }
            out.pixels.assign(texels * 8, 0);
            const std::size_t ch = out.channels;
            constexpr std::uint16_t kOne = 65535u;
            for (std::size_t i = 0; i < texels; ++i) {
                std::memcpy(out.pixels.data() + i * 8, bytes.data() + i * ch * 2, ch * 2);
                std::memcpy(out.pixels.data() + i * 8 + 6, &kOne, 2);
            }
            return true;
        }
        if (format == rhi::Format::RGBA16Float) {
            out.format = PixelFormat::RGBA32F;
            out.channels = 4;
            out.pixels.resize(texels * 16);
            for (std::size_t i = 0; i < texels * 4; ++i) {
                std::uint16_t h = 0;
                std::memcpy(&h, bytes.data() + i * 2, 2);
                const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 31u, man = h & 1023u;
                float v = exp == 0 ? std::ldexp(static_cast<float>(man), -24) : exp == 31 ? (man == 0 ? INFINITY : NAN) : std::ldexp(static_cast<float>(man | 1024u), static_cast<int>(exp) - 25);
                if (sign != 0) v = -v;
                std::memcpy(out.pixels.data() + i * 4, &v, 4);
            }
            return true;
        }
        if (format == rhi::Format::RGBA32Float) { out.format = PixelFormat::RGBA32F; out.channels = 4; out.pixels.assign(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(need)); return true; }
        error = "decode_texture: unsupported uncompressed format";
        return false;
    }
    if (rhi::format_is_astc(format)) {
        const std::uint32_t fw = rhi::format_block_width(format), fh = rhi::format_block_height(format), cols = (width + fw - 1) / fw, rows = (height + fh - 1) / fh;
        if (bytes.size() < static_cast<std::size_t>(cols) * rows * 16) { error = "decode_texture: too few bytes"; return false; }
        out.format = PixelFormat::RGBA8;
        out.srgb = rhi::format_is_srgb(format);
        out.pixels.assign(static_cast<std::size_t>(width) * height * 4, 0);
        if (fw * fh > 64) { error = "decode_texture: an ASTC footprint above 8x8"; return false; }
        std::uint8_t rgba[8 * 8 * 4];
        for (std::uint32_t by = 0; by < rows; ++by) for (std::uint32_t bx = 0; bx < cols; ++bx) {
            decode_astc_block(bytes.data() + (static_cast<std::size_t>(by) * cols + bx) * 16, fw, fh, out.srgb, rgba);
            for (std::uint32_t y = 0; y < fh && by * fh + y < height; ++y)
                for (std::uint32_t x = 0; x < fw && bx * fw + x < width; ++x) std::memcpy(out.pixels.data() + ((static_cast<std::size_t>(by) * fh + y) * width + bx * fw + x) * 4, rgba + (y * fw + x) * 4, 4);
        }
        return true;
    }
    const std::uint32_t bw = (width + 3) / 4, bh = (height + 3) / 4;
    const std::uint32_t block_bytes = rhi::format_bytes_per_block(format);
    if (bytes.size() < static_cast<std::size_t>(bw) * bh * block_bytes) { error = "decode_texture: too few bytes"; return false; }
    const bool hdr = format == rhi::Format::BC6HFloat;
    out.format = hdr ? PixelFormat::RGBA32F : PixelFormat::RGBA8;
    out.srgb = rhi::format_is_srgb(format);
    out.pixels.assign(static_cast<std::size_t>(width) * height * out.bytes_per_pixel(), 0);
    for (std::uint32_t by = 0; by < bh; ++by) for (std::uint32_t bx = 0; bx < bw; ++bx) {
        const std::uint8_t* src = bytes.data() + (static_cast<std::size_t>(by) * bw + bx) * block_bytes;
        std::uint8_t rgba[64];
        float rgbf[48];
        switch (format) {
            case rhi::Format::BC1Srgb: decode_bc1_block(src, rgba); break;
            case rhi::Format::BC3Srgb: { decode_bc1_block(src + 8, rgba); std::uint8_t a[16]; decode_bc4_block(src, a); for (int i = 0; i < 16; ++i) rgba[i * 4 + 3] = a[i]; break; }
            case rhi::Format::BC4Unorm: { std::uint8_t r[16]; decode_bc4_block(src, r); for (int i = 0; i < 16; ++i) { rgba[i * 4] = r[i]; rgba[i * 4 + 1] = rgba[i * 4 + 2] = 0; rgba[i * 4 + 3] = 255; } break; }
            case rhi::Format::BC5Unorm: { std::uint8_t r[16], g[16]; decode_bc4_block(src, r); decode_bc4_block(src + 8, g); for (int i = 0; i < 16; ++i) { rgba[i * 4] = r[i]; rgba[i * 4 + 1] = g[i]; rgba[i * 4 + 2] = 0; rgba[i * 4 + 3] = 255; } break; }
            case rhi::Format::BC7Srgb: case rhi::Format::BC7Unorm: decode_bc7_block(src, rgba); break;
            case rhi::Format::BC6HFloat: decode_bc6h_block(src, rgbf); break;
            case rhi::Format::Etc2Rgb8Srgb: case rhi::Format::Etc2Rgb8Unorm: decode_etc2_rgb_block(src, rgba); break;
            case rhi::Format::Etc2Rgba8Srgb: case rhi::Format::Etc2Rgba8Unorm: decode_etc2_rgba_block(src, rgba); break;
            case rhi::Format::EacR11Unorm: { std::uint8_t r[16]; decode_eac_r11_block(src, r); for (int i = 0; i < 16; ++i) { rgba[i * 4] = r[i]; rgba[i * 4 + 1] = rgba[i * 4 + 2] = 0; rgba[i * 4 + 3] = 255; } break; }
            case rhi::Format::EacRg11Unorm: { std::uint8_t r[16], g[16]; decode_eac_r11_block(src, r); decode_eac_r11_block(src + 8, g); for (int i = 0; i < 16; ++i) { rgba[i * 4] = r[i]; rgba[i * 4 + 1] = g[i]; rgba[i * 4 + 2] = 0; rgba[i * 4 + 3] = 255; } break; }
            default: error = "decode_texture: unsupported block format"; return false;
        }
        for (std::uint32_t y = 0; y < 4; ++y) for (std::uint32_t x = 0; x < 4; ++x) {
            const std::uint32_t px = bx * 4 + x, py = by * 4 + y;
            if (px >= width || py >= height) continue;
            if (hdr) { float* d = reinterpret_cast<float*>(out.pixels.data()) + (static_cast<std::size_t>(py) * width + px) * 4; d[0] = rgbf[(y * 4 + x) * 3]; d[1] = rgbf[(y * 4 + x) * 3 + 1]; d[2] = rgbf[(y * 4 + x) * 3 + 2]; d[3] = 1.0f; }
            else std::memcpy(out.pixels.data() + (static_cast<std::size_t>(py) * width + px) * 4, rgba + (y * 4 + x) * 4, 4);
        }
    }
    return true;
}

core::Sha256 texture_derivation_key(const core::Sha256& intermediate_hash, const TextureTarget& target, std::uint32_t encoder_version, TextureRole role, std::uint32_t bc6h_version) {
    DerivationKey k;
    k.input("intermediate", intermediate_hash);
    k.input("encoder", "jage-texture");
    k.input("version", static_cast<std::uint64_t>(encoder_version));
    k.input("format", static_cast<std::uint64_t>(target.format));
    const MipSettings& m = target.mips;
    k.input("mips", static_cast<std::uint64_t>(m.enabled ? 1 : 0));
    std::uint32_t cutoff_bits = 0;
    std::memcpy(&cutoff_bits, &m.alpha_cutoff, 4);
    k.input("mip_coverage", m.preserve_coverage ? static_cast<std::uint64_t>(cutoff_bits) + 1 : 0);
    if (m.preserve_coverage && m.coverage_channel != MipSettings{}.coverage_channel) k.input("mip_coverage_channel", static_cast<std::uint64_t>(m.coverage_channel));  // absent for alpha: existing keys stay valid
    k.input("mip_border", static_cast<std::uint64_t>(m.border ? 1 : 0));
    k.input("mip_fade", m.fade_out ? (static_cast<std::uint64_t>(m.fade_start) << 8 | m.fade_end) + 1 : 0);
    k.input("mip_renormalize", static_cast<std::uint64_t>(m.renormalize ? 1 : 0));
    k.input("mip_alpha_transparency", static_cast<std::uint64_t>(m.alpha_transparency ? 1 : 0));
    if (m.pixels) k.input("mip_pixels", std::uint64_t{1});  // absent without it: existing keys stay valid
    k.input("mip_edges", static_cast<std::uint64_t>(m.edge_u) << 4 | static_cast<std::uint64_t>(m.edge_v));
    k.input("max_size", static_cast<std::uint64_t>(target.max_size));
    if (target.rgb_normal) k.input("rgb_normal", std::uint64_t{1});
    k.input("quality", static_cast<std::uint64_t>(target.quality));
    if (target.cube != CubeMapping::None) {  // absent for 2D: existing keys stay valid
        k.input("cube", static_cast<std::uint64_t>(target.cube));
        k.input("cube_version", static_cast<std::uint64_t>(kCubeFacesVersion));
    }
    // ASTC's bytes are astcenc's: its release, JAGE's settings and the preset the quality picks; absent for the other formats
    if (rhi::format_is_astc(target.format)) {
        k.input("astc_encoder", "astcenc " + std::string(kAstcEncoderRelease) + " invariant");
        k.input("astc_version", static_cast<std::uint64_t>(kAstcEncoderVersion));
        k.input("astc_role", static_cast<std::uint64_t>(role));  // the channel layout follows the role
    }
    if (rhi::format_is_etc2(target.format)) k.input("etc2_version", static_cast<std::uint64_t>(kEtc2EncoderVersion));  // JAGE's ETC2 and EAC encoder
    if (target.format == rhi::Format::BC6HFloat && bc6h_version != 0)
        k.input("bc6h_version", static_cast<std::uint64_t>(bc6h_version));
    return k.finish();
}

bool derive_texture(DerivationCache& cache, const Image& intermediate, TextureRole role, const core::Sha256& intermediate_hash, const TextureTarget& target, TextureBlob& out, std::string& error) {
    const core::Sha256 key = texture_derivation_key(intermediate_hash, target, kTextureEncoderVersion, role);
    auto produce = [&](std::vector<std::uint8_t>& produced) {
        auto chain = [&](const Image& img) { const MipBuildScope scope(MipBuildCause::Derivation); return build_mips(img, role, target.max_size, target.mips); };
        std::vector<Image> sources;
        if (target.cube == CubeMapping::None) sources.push_back(intermediate);
        else { std::array<Image, 6> faces; if (!cube_faces(intermediate, target.cube, faces, error)) return false; sources.assign(faces.begin(), faces.end()); }
        TextureBlob blob;
        blob.format = target.format;
        blob.faces = static_cast<std::uint32_t>(sources.size());
        std::vector<Image> tops;
        for (const Image& face : sources) {
            std::vector<Image> mips = chain(face);
            if (mips.empty()) { error = "texture derivation: empty image"; return false; }
            blob.srgb = face.srgb;
            blob.width = mips.front().width;
            blob.height = mips.front().height;
            for (const Image& m : mips) {
                TextureMip tm;
                tm.width = m.width; tm.height = m.height;
                if (!encode_texture(m, role == TextureRole::Normal && target.rgb_normal ? TextureRole::Color : role, target.format, target.quality, tm.bytes, error)) return false;
                note_derivation_work();
                blob.mips.push_back(std::move(tm));
            }
            tops.push_back(std::move(mips.front()));
        }
        texture_mean(tops, blob.mean);
        blob.has_mean = true;
        produced = serialize_texture(blob);
        return true;
    };
    std::vector<std::uint8_t> bytes;
    if (!cache.derive(key, produce, bytes)) { if (error.empty()) error = "texture derivation failed"; return false; }
    if (deserialize_texture(bytes, out)) return true;
    if (!cache.read_only()) {
        (void)platform::remove_file(cache.path_of(key));
        bytes.clear();
        if (!produce(bytes)) { if (error.empty()) error = "texture derivation failed"; return false; }
        (void)cache.write(key, bytes);
        if (deserialize_texture(bytes, out)) return true;
    }
    error = "texture derivation: corrupt cache entry";
    return false;
}

double psnr(const Image& a, const Image& b) noexcept {
    if (a.width != b.width || a.height != b.height) return 0;
    Image a8, b8;
    convert(a, PixelFormat::RGBA8, a8);
    convert(b, PixelFormat::RGBA8, b8);
    double mse = 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < a8.pixels.size(); ++i) { if (i % 4 == 3) continue; const double d = static_cast<double>(a8.pixels[i]) - static_cast<double>(b8.pixels[i]); mse += d * d; ++n; }
    if (n == 0 || mse == 0) return 99.0;
    mse /= static_cast<double>(n);
    return 10.0 * std::log10(255.0 * 255.0 / mse);
}

NormalError normal_angular_error(const Image& a, const Image& b) noexcept {
    NormalError e;
    if (a.width != b.width || a.height != b.height || a.format != PixelFormat::RGBA8 || b.format != PixelFormat::RGBA8 || a.pixels.empty()) return e;
    const auto unpack = [](const std::uint8_t* px, double* n) {
        n[0] = px[0] / 127.5 - 1.0; n[1] = px[1] / 127.5 - 1.0;
        n[2] = std::sqrt(std::max(0.0, 1.0 - n[0] * n[0] - n[1] * n[1]));
        const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        for (int i = 0; i < 3; ++i) n[i] /= len;
    };
    double sum = 0;
    const std::size_t count = static_cast<std::size_t>(a.width) * a.height;
    for (std::size_t i = 0; i < count; ++i) {
        double na[3], nb[3];
        unpack(a.pixels.data() + i * 4, na);
        unpack(b.pixels.data() + i * 4, nb);
        const double deg = core::detmath::acos(std::clamp(na[0] * nb[0] + na[1] * nb[1] + na[2] * nb[2], -1.0, 1.0)) * 57.29577951308232;
        sum += deg;
        e.max_degrees = std::max(e.max_degrees, deg);
    }
    e.mean_degrees = sum / static_cast<double>(count);
    return e;
}

namespace {
int cmd_texture_derive(std::span<const std::string_view> args) {
    std::string in, outp, fmt = "auto", profile = "desktop", compression = "normal", role_arg;
    int quality = -1;
    long max_size = 0;
    bool no_mips = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--out" && i + 1 < args.size()) outp = std::string(args[++i]);
        else if (args[i] == "--format" && i + 1 < args.size()) fmt = std::string(args[++i]);
        else if (args[i] == "--quality" && i + 1 < args.size()) quality = std::atoi(std::string(args[++i]).c_str());
        else if (args[i] == "--profile" && i + 1 < args.size()) profile = std::string(args[++i]);
        else if (args[i] == "--compression" && i + 1 < args.size()) compression = std::string(args[++i]);
        else if (args[i] == "--max-size" && i + 1 < args.size()) max_size = std::atol(std::string(args[++i]).c_str());
        else if (args[i] == "--role" && i + 1 < args.size()) role_arg = std::string(args[++i]);
        else if (args[i] == "--no-mips") no_mips = true;
        else if (!args[i].empty() && args[i][0] != '-') in = std::string(args[i]);
    }
    if (std::find(std::begin(kProfiles), std::end(kProfiles), profile) == std::end(kProfiles)) { std::printf("unknown profile %s (desktop, mobile-astc, mobile-etc2, low)\n", profile.c_str()); return 2; }
    TextureFormatSettings fs;
    TextureRole role = detect_role(in);
    if (in.empty() || !parse_texture_compression(compression, fs.all.compression) || max_size < 0 || max_size > 16384 || (!role_arg.empty() && role_arg != "auto" && !parse_role(role_arg, role))) { std::printf("usage: jage texture-derive <image> [--format auto|bc1|bc3|bc4|bc5|bc7|bc6h|astc4x4|astc5x5|astc6x6|astc8x8|etc2|etc2-rgb|etc2-rgba|eac-r11|eac-rg11|rgba8|r16|rg16|rgba16] [--profile desktop|mobile-astc|mobile-etc2|low] [--role auto|color|normal|roughness|metallic|mask|height|emissive|data] [--compression none|low|normal|high] [--max-size N] [--quality 0..2] [--no-mips] [--out file.jagetex]\n"); return 2; }
    fs.all.max_size = static_cast<std::uint32_t>(max_size);
    std::vector<std::uint8_t> bytes;
    Image img;
    std::string error;
    if (!platform::read_file(in, bytes) || !decode_image(bytes, img, error)) { std::printf("cannot decode %s: %s\n", in.c_str(), error.c_str()); return 1; }
    img.srgb = (role == TextureRole::Color || role == TextureRole::Emissive) && img.format != PixelFormat::RGBA32F;
    MipSettings mips;
    mips.enabled = !no_mips;
    TextureTarget target = texture_target(img, role, profile, fs, mips);
    if (fmt == "auto") target.format = texture_precision_format(img.format, role, img.srgb, fs.for_profile(profile).compression, target.format, img.channels);
    if (fmt == "bc1") target.format = rhi::Format::BC1Srgb; else if (fmt == "bc3") target.format = rhi::Format::BC3Srgb; else if (fmt == "bc4") target.format = rhi::Format::BC4Unorm;
    else if (fmt == "bc5") target.format = rhi::Format::BC5Unorm; else if (fmt == "bc7") target.format = rhi::Format::BC7Srgb; else if (fmt == "bc6h") target.format = rhi::Format::BC6HFloat;
    else if (fmt == "rgba8") target.format = rhi::Format::RGBA8Unorm; else if (fmt == "r16") target.format = rhi::Format::R16Unorm;
    else if (fmt == "rg16") target.format = rhi::Format::RG16Unorm; else if (fmt == "rgba16") target.format = rhi::Format::RGBA16Unorm;
    else if (fmt == "etc2-rgb" || fmt == "etc2") target.format = img.srgb ? rhi::Format::Etc2Rgb8Srgb : rhi::Format::Etc2Rgb8Unorm;
    else if (fmt == "etc2-rgba") target.format = img.srgb ? rhi::Format::Etc2Rgba8Srgb : rhi::Format::Etc2Rgba8Unorm;
    else if (fmt == "eac-r11") target.format = rhi::Format::EacR11Unorm;
    else if (fmt == "eac-rg11") target.format = rhi::Format::EacRg11Unorm;
    else if (fmt.starts_with("astc")) {
        // the footprint asked for, sRGB for an sRGB image
        const std::string_view sizes[] = {"astc4x4", "astc5x5", "astc6x6", "astc8x8"};
        const rhi::Format srgb[] = {rhi::Format::ASTC4x4Srgb, rhi::Format::ASTC5x5Srgb, rhi::Format::ASTC6x6Srgb, rhi::Format::ASTC8x8Srgb};
        const auto at = std::find(std::begin(sizes), std::end(sizes), fmt);
        if (at == std::end(sizes)) { std::printf("unknown format\n"); return 2; }
        target.format = img.srgb ? srgb[at - std::begin(sizes)] : mobile_linear(srgb[at - std::begin(sizes)]);
    } else if (fmt != "auto") { std::printf("unknown format\n"); return 2; }
    if (quality >= 0) target.quality = std::min(quality, 2);
    DerivationCache cache(platform::join(platform::engine_cache_directory(), "derived"));
    TextureBlob blob;
    const auto started = std::chrono::steady_clock::now();
    if (!derive_texture(cache, img, role, core::sha256(bytes), target, blob, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const double derive_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    std::size_t total = 0;
    for (const TextureMip& m : blob.mips) total += m.bytes.size();
    Image back;
    double q = 0;
    // the error against mip 0 of the chain it encoded; a normal map's as the angle of its rebuilt vectors
    const std::vector<Image> top = build_mips(img, role, target.max_size, MipSettings{.enabled = false});
    std::string angle;
    if (!top.empty() && decode_texture(blob.format, blob.width, blob.height, blob.mips.front().bytes, back, error)) {
        back.srgb = top.front().srgb;
        q = psnr(top.front(), back);
        // a single-channel role carries red alone: its error is red's
        if (role == TextureRole::Roughness || role == TextureRole::Metallic || role == TextureRole::Height) {
            Image a8, b8;
            convert(top.front(), PixelFormat::RGBA8, a8);
            convert(back, PixelFormat::RGBA8, b8);
            for (Image* im : {&a8, &b8}) for (std::size_t i = 0; i < im->pixels.size(); i += 4) im->pixels[i + 1] = im->pixels[i + 2] = im->pixels[i];
            a8.srgb = b8.srgb = false;
            q = psnr(a8, b8);
        }
        Image ref8;
        convert(top.front(), PixelFormat::RGBA8, ref8);
        if (role == TextureRole::Normal && back.format == PixelFormat::RGBA8) { const NormalError ne = normal_angular_error(ref8, back); char t[64]; std::snprintf(t, sizeof t, ", angle %.3f deg mean %.2f max", ne.mean_degrees, ne.max_degrees); angle = t; }
    }
    std::printf("%s: %ux%u %s %zu mips %zu bytes, role %s, psnr %.2f dB%s, cache %s, %.1f ms\n", in.c_str(), blob.width, blob.height, std::string(rhi::format_name(blob.format)).c_str(), blob.mips.size(), total, std::string(role_name(role)).c_str(), q, angle.c_str(), cache.hits() > 0 ? "hit" : "miss", derive_ms);
    if (!outp.empty() && !platform::write_file(outp, serialize_texture(blob))) { std::printf("cannot write %s: %s\n", outp.c_str(), platform::write_failure(outp).c_str()); return 1; }
    return 0;
}
}  // namespace
}  // namespace jage::assets

JAGE_COMMAND("texture-derive", "assets", "derive a GPU texture (mips plus block compression) from an image through the cache", "<image> [--format auto] [--profile <desktop|mobile-astc|mobile-etc2|low>] [--role auto] [--compression normal] [--max-size 0] [--quality 1] [--no-mips] [--out file]", &jage::assets::cmd_texture_derive, None,
             {.values = "format profile role compression max-size quality", .paths = "out", .flags = "no-mips", .first = 1});
