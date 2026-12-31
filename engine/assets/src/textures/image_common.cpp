#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "image_header.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/detmath.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {

namespace {
std::atomic<std::uint64_t> g_images_decoded{0};
}  // namespace

std::uint64_t images_decoded() noexcept { return g_images_decoded.load(std::memory_order_relaxed); }

ImageFormat image_format(std::span<const std::uint8_t> b) noexcept {
    if (b.size() >= 8 && b[0] == 137 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') return ImageFormat::Png;
    if (b.size() >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) return ImageFormat::Jpeg;
    if (b.size() >= 4 && b[0] == 0x76 && b[1] == 0x2F && b[2] == 0x31 && b[3] == 0x01) return ImageFormat::Exr;
    if (b.size() >= 2 && b[0] == '#' && b[1] == '?') return ImageFormat::Hdr;
    if (b.size() >= 4 && ((b[0] == 'I' && b[1] == 'I' && (b[2] == 42 || b[2] == 43) && b[3] == 0) || (b[0] == 'M' && b[1] == 'M' && b[2] == 0 && (b[3] == 42 || b[3] == 43)))) return ImageFormat::Tiff;  // 43: BigTIFF, refused by name
    if (b.size() >= 2 && b[0] == 'B' && b[1] == 'M') return ImageFormat::Bmp;
    if (b.size() >= 18) return ImageFormat::Tga;  // TGA has no magic; it is the last resort
    return ImageFormat::Unknown;
}

bool decode_image(std::span<const std::uint8_t> b, Image& out, std::string& error) {
    g_images_decoded.fetch_add(1, std::memory_order_relaxed);
    switch (image_format(b)) {
        case ImageFormat::Png: return decode_png(b, out, error);
        case ImageFormat::Jpeg: return decode_jpeg(b, out, error);
        case ImageFormat::Exr: return decode_exr(b, out, error);
        case ImageFormat::Hdr: return decode_hdr(b, out, error);
        case ImageFormat::Tiff: return decode_tiff(b, out, error);
        case ImageFormat::Bmp: return decode_bmp(b, out, error);
        case ImageFormat::Tga: return decode_tga(b, out, error);
        case ImageFormat::Unknown: break;
    }
    error = "unknown image format";
    return false;
}

bool read_image_header(std::span<const std::uint8_t> b, ImageHeader& out) {
    out = {};
    switch (image_format(b)) {
        case ImageFormat::Png: return png_header(b, out);
        case ImageFormat::Jpeg: return jpeg_header(b, out);
        case ImageFormat::Exr: return exr_header(b, out);
        case ImageFormat::Hdr: return hdr_header(b, out);
        case ImageFormat::Tiff: return tiff_header(b, out);
        case ImageFormat::Bmp: return bmp_header(b, out);
        case ImageFormat::Tga: return tga_header(b, out);
        case ImageFormat::Unknown: break;
    }
    return false;
}

bool decode_image_rgba8(std::span<const std::uint8_t> bytes, Image& out, std::string& error) {
    Image decoded;
    if (!decode_image(bytes, decoded, error)) return false;
    if (decoded.format != PixelFormat::RGBA32F) return to_rgba8(std::move(decoded), out, error);
    const bool exr = bytes.size() >= 4 && bytes[0] == 0x76 && bytes[1] == 0x2F && bytes[2] == 0x31 && bytes[3] == 0x01;
    const bool tiff = bytes.size() >= 2 && ((bytes[0] == 'I' && bytes[1] == 'I') || (bytes[0] == 'M' && bytes[1] == 'M'));
    error = std::string("an ") + (exr ? "OpenEXR" : tiff ? "floating-point TIFF" : "HDR (Radiance)") + " image is high dynamic range and has no 8-bit form";
    return false;
}

bool load_image_rgba8(const std::string& file, Image& out, std::string_view subsystem) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (!platform::read_file(file, bytes)) error = "the file cannot be read";
    else if (decode_image_rgba8(bytes, out, error)) return true;
    core::emit(core::Severity::Warning, subsystem, "image " + file + " did not load: " + error);
    return false;
}

bool to_rgba8(Image&& image, Image& out, std::string& error) {
    switch (image.format) {
        case PixelFormat::RGBA8: out = std::move(image); return true;
        case PixelFormat::RGBA16: convert(image, PixelFormat::RGBA8, out); return true;
        default: break;
    }
    error = "a 32-bit float image is high dynamic range and has no 8-bit form";
    return false;
}

float srgb_to_linear(float v) noexcept { return v <= 0.04045f ? v / 12.92f : static_cast<float>(jage::core::detmath::pow(static_cast<double>((v + 0.055f) / 1.055f), static_cast<double>(2.4f))); }
float linear_to_srgb(float v) noexcept { return v <= 0.0031308f ? v * 12.92f : 1.055f * static_cast<float>(jage::core::detmath::pow(static_cast<double>(v), static_cast<double>(1.0f / 2.4f))) - 0.055f; }

void convert(const Image& in, PixelFormat format, Image& out) {
    out.width = in.width; out.height = in.height; out.srgb = in.srgb; out.format = format; out.channels = in.channels;
    const std::size_t n = static_cast<std::size_t>(in.width) * in.height * 4;
    out.pixels.resize(n * (format == PixelFormat::RGBA8 ? 1 : format == PixelFormat::RGBA16 ? 2 : 4));
    auto read = [&](std::size_t i) -> float {
        switch (in.format) {
            case PixelFormat::RGBA8: return static_cast<float>(in.pixels[i]) / 255.0f;
            case PixelFormat::RGBA16: return static_cast<float>(reinterpret_cast<const std::uint16_t*>(in.pixels.data())[i]) / 65535.0f;
            case PixelFormat::RGBA32F: return reinterpret_cast<const float*>(in.pixels.data())[i];
        }
        return 0;
    };
    for (std::size_t i = 0; i < n; ++i) {
        const float v = read(i);
        switch (format) {
            case PixelFormat::RGBA8: out.pixels[i] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(std::clamp(v, 0.0f, 1.0f) * 255.0f))); break;
            case PixelFormat::RGBA16: reinterpret_cast<std::uint16_t*>(out.pixels.data())[i] = static_cast<std::uint16_t>(jage::core::saturate_cast<long>(std::round(std::clamp(v, 0.0f, 1.0f) * 65535.0f))); break;
            case PixelFormat::RGBA32F: reinterpret_cast<float*>(out.pixels.data())[i] = v; break;
        }
    }
}

std::vector<std::uint8_t> serialize_image(const Image& img, TextureRole role) {
    std::vector<std::uint8_t> out(reinterpret_cast<const std::uint8_t*>("JAGEIMG1"), reinterpret_cast<const std::uint8_t*>("JAGEIMG1") + 8);
    auto u32 = [&](std::uint32_t v) { const auto* p = reinterpret_cast<const std::uint8_t*>(&v); out.insert(out.end(), p, p + 4); };
    u32(img.width); u32(img.height); u32(static_cast<std::uint32_t>(img.format)); u32(img.srgb ? 1u : 0u); u32(static_cast<std::uint32_t>(role));
    out.insert(out.end(), img.pixels.begin(), img.pixels.end());
    return out;
}

bool stored_image_shape(std::span<const std::uint8_t> b, std::uint64_t file_bytes, Image& out, TextureRole& role) {
    if (b.size() < kStoredImageHead || file_bytes < kStoredImageHead || std::memcmp(b.data(), "JAGEIMG1", 8) != 0) return false;
    std::uint32_t v[5];
    std::memcpy(v, b.data() + 8, 20);
    if (v[0] == 0 || v[1] == 0 || v[0] > kMaxImageSide || v[1] > kMaxImageSide || v[2] > static_cast<std::uint32_t>(PixelFormat::RGBA32F) || v[4] > static_cast<std::uint32_t>(TextureRole::Data)) return false;
    out.width = v[0]; out.height = v[1]; out.format = static_cast<PixelFormat>(v[2]); out.srgb = v[3] != 0; role = static_cast<TextureRole>(v[4]);
    return static_cast<std::uint64_t>(out.width) * out.height * out.bytes_per_pixel() <= file_bytes - kStoredImageHead;
}

bool deserialize_image(std::span<const std::uint8_t> b, Image& out, TextureRole& role) {
    if (!stored_image_shape(b, b.size(), out, role)) return false;
    const std::size_t bytes = static_cast<std::size_t>(out.width) * out.height * out.bytes_per_pixel();
    out.pixels.assign(b.begin() + kStoredImageHead, b.begin() + kStoredImageHead + static_cast<std::ptrdiff_t>(bytes));
    return true;
}

Image placeholder_image(TextureRole role) {
    Image img;
    img.width = img.height = 16;
    img.format = PixelFormat::RGBA8;
    img.srgb = role == TextureRole::Color || role == TextureRole::Emissive;
    img.pixels.resize(16 * 16 * 4);
    for (std::uint32_t y = 0; y < 16; ++y) for (std::uint32_t x = 0; x < 16; ++x) {
        std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(y) * 16 + x) * 4;
        const bool odd = ((x / 4) + (y / 4)) % 2 != 0;
        if (role == TextureRole::Color || role == TextureRole::Emissive) { px[0] = odd ? 0 : 255; px[1] = 0; px[2] = odd ? 0 : 255; }  // magenta and black: unmistakable and visibly not content
        else if (role == TextureRole::Normal) { px[0] = 128; px[1] = 128; px[2] = 255; }                                                   // a flat normal
        else px[0] = px[1] = px[2] = 128;
        px[3] = 255;
    }
    return img;
}

std::string_view role_name(TextureRole r) noexcept {
    switch (r) { case TextureRole::Color: return "color"; case TextureRole::Normal: return "normal"; case TextureRole::Roughness: return "roughness"; case TextureRole::Metallic: return "metallic"; case TextureRole::Mask: return "mask"; case TextureRole::Height: return "height"; case TextureRole::Emissive: return "emissive"; case TextureRole::Data: return "data"; }
    return "color";
}
bool parse_role(std::string_view name, TextureRole& out) noexcept {
    for (int i = 0; i <= static_cast<int>(TextureRole::Data); ++i) if (role_name(static_cast<TextureRole>(i)) == name) { out = static_cast<TextureRole>(i); return true; }
    return false;
}

TextureRole detect_role(std::string_view filename) noexcept {
    std::string stem(filename);
    const std::size_t slash = stem.find_last_of('/');
    if (slash != std::string::npos) stem = stem.substr(slash + 1);
    const std::size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos) stem = stem.substr(0, dot);
    for (char& c : stem) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    auto ends = [&](std::string_view t) { return stem.size() >= t.size() && stem.compare(stem.size() - t.size(), t.size(), t) == 0; };
    if (ends("_n") || ends("_nrm") || ends("_normal") || ends("_nor") || ends("_norm")) return TextureRole::Normal;
    if (ends("_r") || ends("_rough") || ends("_roughness")) return TextureRole::Roughness;
    if (ends("_m") || ends("_metal") || ends("_metallic") || ends("_metalness")) return TextureRole::Metallic;
    if (ends("_mask") || ends("_orm") || ends("_ao") || ends("_occlusion") || ends("_mra")) return TextureRole::Mask;
    if (ends("_h") || ends("_height") || ends("_disp") || ends("_displacement")) return TextureRole::Height;
    if (ends("_e") || ends("_emissive") || ends("_emission") || ends("_glow")) return TextureRole::Emissive;
    if (ends("_data") || ends("_lut") || ends("_flow")) return TextureRole::Data;
    return TextureRole::Color;
}

}  // namespace jage::assets
