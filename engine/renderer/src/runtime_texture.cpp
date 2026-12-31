// source: w3c2026, own, manual 15 "Runtime textures"
#include "jage/renderer/runtime_texture.hpp"

#include "texture_texel.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"

namespace jage::renderer {

namespace {
float clamp01(float v) noexcept { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : (v > 0.0f ? 1.0f : 0.0f); }
std::uint8_t unorm8(float v) noexcept { return static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(clamp01(v) * 255.0f))); }
bool refuse(const std::string& why) { core::emit(core::Severity::Error, "renderer", "runtime texture: " + why); return false; }
}  // namespace

float linear_to_srgb(float v) noexcept {
    v = clamp01(v);
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}

RuntimeTexture::RuntimeTexture(std::uint32_t width, std::uint32_t height, TextureFormat format, bool linear) : width_(width), height_(height), format_(format), linear_(linear) {
    bytes_.resize(static_cast<std::size_t>(width) * height * texture_layout(format).bytes);
}

schema::Color load_texel(rhi::Format format, const std::uint8_t* p) noexcept {
    using F = rhi::Format;
    const auto word = [](const std::uint8_t* q) { std::uint16_t v; std::memcpy(&v, q, 2); return v; };
    switch (format) {
        case F::R8Unorm: return {p[0] / 255.0f, 0, 0, 1};
        case F::RG8Unorm: return {p[0] / 255.0f, p[1] / 255.0f, 0, 1};
        case F::RGBA8Srgb:
        case F::RGBA8Unorm: return {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f, p[3] / 255.0f};
        case F::R16Unorm: return {word(p) / 65535.0f, 0, 0, 1};
        case F::R16Float: return {half_bits_to_float(word(p)), 0, 0, 1};
        case F::RG16Float: return {half_bits_to_float(word(p)), half_bits_to_float(word(p + 2)), 0, 1};
        case F::R32Float:
        case F::RG32Float:
        case F::RGBA32Float: {
            float v[4] = {0, 0, 0, 1};
            std::memcpy(v, p, format == F::R32Float ? 4u : format == F::RG32Float ? 8u : 16u);
            return {v[0], v[1], v[2], v[3]};
        }
        default: return {};
    }
}

void store_texel(rhi::Format format, std::uint8_t* p, const schema::Color& c) noexcept {
    using F = rhi::Format;
    const auto word = [](std::uint8_t* q, std::uint16_t v) { std::memcpy(q, &v, 2); };
    switch (format) {
        case F::R8Unorm: p[0] = unorm8(c.r); break;
        case F::RG8Unorm: p[0] = unorm8(c.r); p[1] = unorm8(c.g); break;
        case F::RGBA8Srgb:
        case F::RGBA8Unorm: p[0] = unorm8(c.r); p[1] = unorm8(c.g); p[2] = unorm8(c.b); p[3] = unorm8(c.a); break;
        case F::R16Unorm: word(p, core::saturate_cast<std::uint16_t>(std::round(clamp01(c.r) * 65535.0f))); break;
        case F::R16Float: word(p, assets::half_from_float(c.r)); break;
        case F::RG16Float: word(p, assets::half_from_float(c.r)); word(p + 2, assets::half_from_float(c.g)); break;
        case F::R32Float:
        case F::RG32Float:
        case F::RGBA32Float: {
            const float v[4] = {c.r, c.g, c.b, c.a};
            std::memcpy(p, v, format == F::R32Float ? 4u : format == F::RG32Float ? 8u : 16u);
            break;
        }
        default: break;
    }
}

void RuntimeTexture::mark_dirty(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) noexcept {
    if (x >= width_ || y >= height_ || w == 0 || h == 0) return;
    const std::uint32_t x1 = x + std::min(w, width_ - x), y1 = y + std::min(h, height_ - y);
    blank_ = false;
    grow_dirty(x, y, x1, y1);
}

void RuntimeTexture::mark_cleared() noexcept {
    if (blank_) grow_dirty(0, 0, width_, height_);
}

void RuntimeTexture::grow_dirty(std::uint32_t x, std::uint32_t y, std::uint32_t x1, std::uint32_t y1) noexcept {
    if (dirty_x1_ <= dirty_x0_ || dirty_y1_ <= dirty_y0_) { dirty_x0_ = x; dirty_y0_ = y; dirty_x1_ = x1; dirty_y1_ = y1; return; }
    dirty_x0_ = std::min(dirty_x0_, x); dirty_y0_ = std::min(dirty_y0_, y);
    dirty_x1_ = std::max(dirty_x1_, x1); dirty_y1_ = std::max(dirty_y1_, y1);
}

void RuntimeTexture::store(std::size_t i, const schema::Color& c) noexcept {
    const auto layout = texture_layout(format_);
    store_texel(layout.storage, bytes_.data() + i * layout.bytes, c);
}

void RuntimeTexture::set_pixel(std::uint32_t x, std::uint32_t y, const schema::Color& c) noexcept {
    if (x >= width_ || y >= height_) return;
    mark_dirty(x, y, 1, 1);
    store(static_cast<std::size_t>(y) * width_ + x, c);
    ++version_;
    ++pixels_version_;
}

schema::Color RuntimeTexture::get_pixel(std::uint32_t x, std::uint32_t y) const noexcept {
    x = std::min(x, width_ == 0 ? 0 : width_ - 1);
    y = std::min(y, height_ == 0 ? 0 : height_ - 1);
    if (bytes_.empty()) return {};
    const std::size_t i = static_cast<std::size_t>(y) * width_ + x;
    const auto layout = texture_layout(format_);
    return load_texel(layout.storage, bytes_.data() + i * layout.bytes);
}

bool RuntimeTexture::set_pixels(std::span<const schema::Color> pixels) { return set_pixels(0, 0, width_, height_, pixels); }

bool RuntimeTexture::set_pixels(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, std::span<const schema::Color> pixels) {
    if (x > width_ || y > height_ || w > width_ - x || h > height_ - y) return refuse("block outside the texture");
    if (pixels.size() != static_cast<std::size_t>(w) * h) return refuse("set_pixels needs " + std::to_string(static_cast<std::size_t>(w) * h) + " colours, got " + std::to_string(pixels.size()));
    for (std::uint32_t row = 0; row < h; ++row) for (std::uint32_t col = 0; col < w; ++col) store(static_cast<std::size_t>(y + row) * width_ + x + col, pixels[static_cast<std::size_t>(row) * w + col]);
    mark_dirty(x, y, w, h);
    version_ += pixels.size() + 1;
    pixels_version_ += pixels.size() + 1;
    return true;
}

std::vector<schema::Color> RuntimeTexture::get_pixels() const { return get_pixels(0, 0, width_, height_); }

std::vector<schema::Color> RuntimeTexture::get_pixels(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) const {
    std::vector<schema::Color> out;
    if (x > width_ || y > height_ || w > width_ - x || h > height_ - y) { (void)refuse("block outside the texture"); return out; }
    out.reserve(static_cast<std::size_t>(w) * h);
    for (std::uint32_t row = 0; row < h; ++row) for (std::uint32_t col = 0; col < w; ++col) out.push_back(get_pixel(x + col, y + row));
    return out;
}

void RuntimeTexture::store32(std::size_t texel, const Color32* from, std::size_t count) noexcept {
    if (format_ == TextureFormat::RGBA8) { std::memcpy(bytes_.data() + texel * 4, from, count * 4); return; }
    for (std::size_t i = 0; i < count; ++i) {
        const Color32& c = from[i];
        store(texel + i, {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f});
    }
}

bool RuntimeTexture::set_raw_row(std::uint32_t x, std::uint32_t y, std::span<const std::uint8_t> row) noexcept {
    const auto stride = texture_layout(format_).bytes;
    if (y >= height_ || x >= width_ || row.empty() || row.size() % stride != 0 || row.size() / stride > width_ - x) return false;
    std::memmove(bytes_.data() + (static_cast<std::size_t>(y) * width_ + x) * stride, row.data(), row.size());
    mark_dirty(x, y, static_cast<std::uint32_t>(row.size() / stride), 1);
    ++version_;
    ++pixels_version_;
    return true;
}

bool RuntimeTexture::exchange_rgba8(std::vector<std::uint8_t>& pixels) noexcept {
    if (format_ != TextureFormat::RGBA8 || pixels.size() != bytes_.size()) return false;
    bytes_.swap(pixels);
    mark_dirty(0, 0, width_, height_);
    ++version_;
    ++pixels_version_;
    return true;
}

bool RuntimeTexture::set_pixels32(std::span<const Color32> pixels) {
    if (pixels.size() != static_cast<std::size_t>(width_) * height_) return refuse("set_pixels32 needs width x height colours");
    return set_pixels32(0, 0, width_, height_, pixels);
}

bool RuntimeTexture::set_pixels32(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, std::span<const Color32> pixels) {
    if (x > width_ || y > height_ || w > width_ - x || h > height_ - y) return refuse("block outside the texture");
    if (pixels.size() != static_cast<std::size_t>(w) * h) return refuse("set_pixels32 needs " + std::to_string(static_cast<std::size_t>(w) * h) + " colours, got " + std::to_string(pixels.size()));
    for (std::uint32_t row = 0; row < h; ++row) store32(static_cast<std::size_t>(y + row) * width_ + x, pixels.data() + static_cast<std::size_t>(row) * w, w);
    mark_dirty(x, y, w, h);
    ++version_;
    ++pixels_version_;
    return true;
}

std::vector<Color32> RuntimeTexture::get_pixels32() const {
    std::vector<Color32> out(static_cast<std::size_t>(width_) * height_);
    if (format_ == TextureFormat::RGBA8) {
        if (!out.empty()) std::memcpy(out.data(), bytes_.data(), bytes_.size());
        return out;
    }
    const auto layout = texture_layout(format_);
    for (std::size_t i = 0; i < out.size(); ++i) {
        const auto v = load_texel(layout.storage, bytes_.data() + i * layout.bytes);
        out[i] = {unorm8(v.r), unorm8(v.g), unorm8(v.b), unorm8(v.a)};
    }
    return out;
}

bool RuntimeTexture::load_image(std::span<const std::uint8_t> encoded, std::string& error) {
    if (encoded.size() >= 8 && std::memcmp(encoded.data(), "JAGETXA1", 8) == 0) {
        assets::TextureFile file;
        if (!assets::deserialize_texture_file(encoded, file, error)) return false;
        if (file.kind != assets::TextureFile::Kind::Texture2D) { error = "expected a 2D texture"; return false; }
        width_ = file.width;
        height_ = file.height;
        format_ = file.texel_format();
        linear_ = !file.srgb;
        sampler = file.sampler;
        if (file.float_texels) {
            bytes_.resize(file.floats.size() * sizeof(float));
            std::memcpy(bytes_.data(), file.floats.data(), bytes_.size());
        } else bytes_ = std::move(file.rgba8);
        clear_dirty();
        mark_dirty(0, 0, width_, height_);
        ++version_;
        ++pixels_version_;
        return true;
    }
    assets::Image img;
    if (!assets::decode_image(encoded, img, error)) return false;
    width_ = img.width; height_ = img.height;
    if (img.format == assets::PixelFormat::RGBA8) { format_ = TextureFormat::RGBA8; bytes_ = std::move(img.pixels); }
    else {
        format_ = TextureFormat::RGBAFloat;
        const std::size_t n = static_cast<std::size_t>(width_) * height_ * 4;
        bytes_.assign(n * 4, 0);
        for (std::size_t i = 0; i < n; ++i) {
            float v = 0;
            if (img.format == assets::PixelFormat::RGBA32F) std::memcpy(&v, img.pixels.data() + i * 4, 4);
            else { std::uint16_t u = 0; std::memcpy(&u, img.pixels.data() + i * 2, 2); v = u / 65535.0f; }
            std::memcpy(bytes_.data() + i * 4, &v, 4);
        }
    }
    clear_dirty();
    mark_dirty(0, 0, width_, height_);
    blank_ = false;
    ++version_;
    ++pixels_version_;
    return true;
}

assets::Image RuntimeTexture::image() const {
    assets::Image img;
    img.width = width_; img.height = height_;
    img.srgb = format_ == TextureFormat::RGBA8 && !linear_;
    img.channels = static_cast<std::uint8_t>(texture_layout(format_).channels);
    if (format_ == TextureFormat::RGBAFloat) {
        img.format = assets::PixelFormat::RGBA32F;
        img.pixels = bytes_;
    } else if (format_ == TextureFormat::R16Float || format_ == TextureFormat::RG16Float || format_ == TextureFormat::R16) {
        img.format = assets::PixelFormat::RGBA32F;
        const auto layout = texture_layout(format_);
        img.pixels.resize(static_cast<std::size_t>(width_) * height_ * 16);
        for (std::size_t i = 0; i < img.pixels.size() / 16; ++i)
            store_texel(rhi::Format::RGBA32Float, img.pixels.data() + i * 16, load_texel(layout.storage, bytes_.data() + i * layout.bytes));
    } else {
        img.format = assets::PixelFormat::RGBA8;
        img.pixels = rgba8_rect(0, 0, width_, height_);
    }
    return img;
}

assets::Image RuntimeTexture::rgba8() const {
    assets::Image img;
    img.width = width_; img.height = height_;
    img.format = assets::PixelFormat::RGBA8;
    img.pixels = rgba8_rect(0, 0, width_, height_);
    return img;
}

std::vector<std::uint8_t> RuntimeTexture::rgba8_rect(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) const {
    if (w == 0 || h == 0 || x > width_ || y > height_ || w > width_ - x || h > height_ - y) return {};
    if (format_ == TextureFormat::RGBA8 && w == width_ && h == height_) return bytes_;
    const auto layout = texture_layout(format_);
    const std::size_t row_bytes = static_cast<std::size_t>(w) * 4u;
    std::vector<std::uint8_t> out(row_bytes * h);
    for (std::uint32_t yy = 0; yy < h; ++yy) {
        const auto* from = bytes_.data() + (static_cast<std::size_t>(y + yy) * width_ + x) * layout.bytes;
        auto* to = out.data() + static_cast<std::size_t>(yy) * row_bytes;
        if (format_ == TextureFormat::RGBA8) std::memcpy(to, from, row_bytes);
        else for (std::size_t i = 0; i < w; ++i) store_texel(rhi::Format::RGBA8Unorm, to + i * 4, load_texel(layout.storage, from + i * layout.bytes));
    }
    return out;
}

std::vector<std::uint8_t> RuntimeTexture::encode_texture() const {
    if (bytes_.empty()) return {};
    assets::TextureFile file;
    file.width = width_;
    file.height = height_;
    file.format = format_;
    file.srgb = format_ == TextureFormat::RGBA8 && !linear_;
    file.sampler = sampler;
    file.float_texels = format_ == TextureFormat::RGBAFloat;
    if (file.float_texels) {
        file.floats.resize(bytes_.size() / sizeof(float));
        std::memcpy(file.floats.data(), bytes_.data(), bytes_.size());
    } else file.rgba8 = bytes_;
    std::vector<std::uint8_t> out;
    std::string error;
    if (!assets::serialize_texture_file(file, out, error)) refuse(error);
    return out;
}

std::vector<std::uint8_t> RuntimeTexture::encode_png() const { return assets::encode_png(rgba8()); }

std::vector<std::uint8_t> RuntimeTexture::encode_jpeg(int quality) const { return renderer::encode_jpeg(rgba8(), quality); }

std::vector<std::uint8_t> encode_jpeg(const assets::Image& rgba8, int quality) {
    if (rgba8.width == 0 || rgba8.height == 0) return {};
    if (rgba8.width > 65535 || rgba8.height > 65535) {
        core::emit(core::Severity::Error, "renderer", "encode_jpeg: dimensions " + std::to_string(rgba8.width) + "x" + std::to_string(rgba8.height) + " exceed the JPEG 65535 limit");
        return {};
    }
    return assets::encode_jpeg(rgba8, quality);
}

}  // namespace jage::renderer
