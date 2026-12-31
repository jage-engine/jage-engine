#pragma once
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {

enum class TextureFormat : std::uint8_t { RGBA8 = 0, RGBAFloat = 1, RG8 = 2, R8 = 3, R16 = 4, R16Float = 5, RG16Float = 6 };

struct TextureLayout {
    std::string_view name;
    rhi::Format storage;
    std::uint32_t bytes;
    std::uint32_t channels;
};

inline constexpr TextureLayout texture_layouts[] = {
    {"RGBA8", rhi::Format::RGBA8Unorm, 4, 4}, {"RGBAFloat", rhi::Format::RGBA32Float, 16, 4},
    {"RG8", rhi::Format::RG8Unorm, 2, 2}, {"R8", rhi::Format::R8Unorm, 1, 1}, {"R16", rhi::Format::R16Unorm, 2, 1},
    {"R16Float", rhi::Format::R16Float, 2, 1}, {"RG16Float", rhi::Format::RG16Float, 4, 2}
};

[[nodiscard]] constexpr TextureLayout texture_layout(TextureFormat format) noexcept {
    const auto i = static_cast<std::size_t>(format);
    return texture_layouts[i < std::size(texture_layouts) ? i : 0];
}

[[nodiscard]] float texture_half_value(std::uint16_t bits) noexcept;

// A texture that carries its texels and sampler state itself: the ".texture" file "JAGETXA1" (manual chapter 10, "Texture files").
struct TextureFile {
    enum class Kind : std::uint8_t { Texture2D = 0, Texture3D = 1, Cube = 2 } kind = Kind::Texture2D;
    std::string name;
    std::uint32_t width = 0, height = 0, depth = 1;
    bool float_texels = false;          // RGBA32F texels in `floats` (2D only); otherwise bytes in `rgba8`
    bool srgb = false;                  // RGBA8 colour data in sRGB
    SamplerSettings sampler;
    std::vector<std::uint8_t> rgba8;    // x fastest, rows from v = 0, then slices or the faces +X, -X, +Y, -Y, +Z, -Z
    std::vector<float> floats;          // RGBA32F texels in the same order
    TextureFormat format = TextureFormat::RGBA8;
    [[nodiscard]] TextureFormat texel_format() const noexcept { return float_texels ? TextureFormat::RGBAFloat : format; }
    [[nodiscard]] bool packed() const noexcept { return texture_layout(texel_format()).channels < 4; }
    [[nodiscard]] std::uint32_t layers() const noexcept { return kind == Kind::Cube ? 6u : depth; }
};
constexpr std::uint32_t kTextureFileMaxSide = 16384;   // 2D and cube
constexpr std::uint32_t kTextureFileMaxSide3D = 2048;   // each side of a 3D texture
constexpr std::uint32_t kTextureFileMaxName = 1024;
// false with `error` naming what the reader would refuse: sides, depth, enums, sampler range, name and texel count
[[nodiscard]] bool texture_file_valid(const TextureFile& texture, std::string& error);
// false with `error` for a texture texture_file_valid refuses; `out` then stays empty
[[nodiscard]] bool serialize_texture_file(const TextureFile& texture, std::vector<std::uint8_t>& out, std::string& error);
// false with `error` naming the defect; sizes and counts are checked against the bytes before anything is allocated
[[nodiscard]] bool deserialize_texture_file(std::span<const std::uint8_t> bytes, TextureFile& out, std::string& error);
// the file at `path`, mapped: outside a mounted pack refused like deserialize_texture_file before its size is allocated
[[nodiscard]] bool read_texture_file(std::string_view path, TextureFile& out, std::string& error);
// read_texture_file without the texels: kind, sides, format, sampler state and name, the file's length checked as well
[[nodiscard]] bool read_texture_file_header(std::string_view path, TextureFile& out, std::string& error);
// a 2D texture file as an image (RGBA8 or RGBA32F, rows top-down as stored)
[[nodiscard]] Image texture_file_image(const TextureFile& texture);
// face f of a cube texture file as an RGBA8 image
[[nodiscard]] Image texture_file_face(const TextureFile& texture, std::uint32_t face);

}  // namespace jage::assets

JAGE_FP_STRICT_END
