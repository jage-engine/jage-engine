#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/texture_file.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/schema/types.hpp"

// A texture built in code (manual chapter 15, "Runtime textures"): CPU pixels, uploaded by Renderer::apply_texture.
namespace jage::renderer {

struct Color32 {
    std::uint8_t r = 0, g = 0, b = 0, a = 0;
    friend bool operator==(const Color32&, const Color32&) = default;
};

// A block of texels, (x, y) its top-left one; empty when it has no width or no height.
struct TextureRect {
    std::uint32_t x = 0, y = 0, width = 0, height = 0;
    [[nodiscard]] bool empty() const noexcept { return width == 0 || height == 0; }
    friend bool operator==(const TextureRect&, const TextureRect&) = default;
};

using assets::TextureFormat;
using assets::TextureLayout;
using assets::texture_layout;
using assets::texture_layouts;

// Rows top-down as assets::Image: (0, 0) is the top-left texel, v = 0 samples the top row.
class RuntimeTexture {
public:
    RuntimeTexture() = default;
    RuntimeTexture(std::uint32_t width, std::uint32_t height, TextureFormat format = TextureFormat::RGBA8, bool linear = false);
    [[nodiscard]] std::uint32_t width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t height() const noexcept { return height_; }
    [[nodiscard]] TextureFormat format() const noexcept { return format_; }
    [[nodiscard]] bool linear() const noexcept { return linear_ || texture_layout(format_).channels < 4; }  // RGBA8 only: false samples as sRGB colour
    // Colours are stored as given (no colour space conversion); RGBA8 clamps to 0..1 and rounds.
    void set_pixel(std::uint32_t x, std::uint32_t y, const schema::Color& c) noexcept;
    [[nodiscard]] schema::Color get_pixel(std::uint32_t x, std::uint32_t y) const noexcept;
    bool set_pixels(std::span<const schema::Color> pixels);  // width x height, rows top-down
    bool set_pixels(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, std::span<const schema::Color> pixels);
    [[nodiscard]] std::vector<schema::Color> get_pixels() const;
    [[nodiscard]] std::vector<schema::Color> get_pixels(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) const;
    bool set_raw_row(std::uint32_t x, std::uint32_t y, std::span<const std::uint8_t> row) noexcept;
    bool exchange_rgba8(std::vector<std::uint8_t>& pixels) noexcept;
    bool set_pixels32(std::span<const Color32> pixels);
    bool set_pixels32(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, std::span<const Color32> pixels);
    [[nodiscard]] std::vector<Color32> get_pixels32() const;
    // Decodes PNG, JPEG, TGA, HDR, EXR, TIFF or BMP and takes its size; an HDR source makes the texture RGBAFloat.
    bool load_image(std::span<const std::uint8_t> encoded, std::string& error);
    [[nodiscard]] assets::Image image() const;               // expanded for image operations
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept JAGE_LIFETIMEBOUND { return bytes_; }
    // The texels as RGBA8 rows top-down, RGBAFloat clamped to 0..1: what the encoders read, a copy safe to encode on another thread.
    [[nodiscard]] assets::Image rgba8() const;
    [[nodiscard]] std::vector<std::uint8_t> rgba8_rect(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) const;
    [[nodiscard]] std::vector<std::uint8_t> encode_texture() const;
    [[nodiscard]] std::vector<std::uint8_t> encode_png() const;  // assets::encode_png(rgba8())
    [[nodiscard]] std::vector<std::uint8_t> encode_jpeg(int quality = 75) const;  // baseline 8-bit YCbCr JFIF, quality clamped to 1..100
    assets::SamplerSettings sampler;                         // filter, anisotropy, wrap; read at apply
    [[nodiscard]] std::uint64_t version() const noexcept { return version_; }
    void touch() noexcept { ++version_; }
    // Bumped by the pixel writes only: a sampler change or an apply leaves it, so a UI image does not upload for them (manual 13).
    [[nodiscard]] std::uint64_t pixels_version() const noexcept { return pixels_version_; }
    // The texels written since the last clear_dirty as one block (what apply_texture uploads); empty when none were.
    [[nodiscard]] TextureRect dirty() const noexcept { return dirty_x1_ > dirty_x0_ && dirty_y1_ > dirty_y0_ ? TextureRect{dirty_x0_, dirty_y0_, dirty_x1_ - dirty_x0_, dirty_y1_ - dirty_y0_} : TextureRect{}; }
    void clear_dirty() noexcept { dirty_x0_ = dirty_y0_ = dirty_x1_ = dirty_y1_ = 0; }
    void mark_dirty(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) noexcept;  // clipped to the texture
    void mark_cleared() noexcept;  // a texture not written since it was made: the GPU texture it replaces takes the fill at the next apply
    [[nodiscard]] bool blank() const noexcept { return blank_; }  // not written since it was made: every texel is the fill
    // A resize keeps counting on from the texture it replaces: the cleared pixels are a change for every reader.
    void continue_versions(const RuntimeTexture& before) noexcept {
        version_ = before.version_ + 1;
        pixels_version_ = before.pixels_version_ + 1;
    }

private:
    std::uint32_t width_ = 0, height_ = 0;
    TextureFormat format_ = TextureFormat::RGBA8;
    bool linear_ = false;
    std::vector<std::uint8_t> bytes_;
    std::uint64_t version_ = 1;
    std::uint64_t pixels_version_ = 1;
    std::uint32_t dirty_x0_ = 0, dirty_y0_ = 0, dirty_x1_ = 0, dirty_y1_ = 0;
    bool blank_ = true;
    void store32(std::size_t texel, const Color32* from, std::size_t count) noexcept;
    void store(std::size_t texel, const schema::Color& c) noexcept;
    void grow_dirty(std::uint32_t x, std::uint32_t y, std::uint32_t x1, std::uint32_t y1) noexcept;
};

[[nodiscard]] float linear_to_srgb(float v) noexcept;
// Baseline JPEG of an RGBA8 image (RuntimeTexture::rgba8); empty with no texels or a side over 65535. Touches no shared state.
[[nodiscard]] std::vector<std::uint8_t> encode_jpeg(const assets::Image& rgba8, int quality = 75);

}  // namespace jage::renderer
