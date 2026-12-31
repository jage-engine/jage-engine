#include "device_base.hpp"

#include <cstddef>

namespace jage::rhi {

namespace {
constexpr FormatInfo kFormats[] = {
    {0, false, false, false, "unknown"},
    {1, false, false, false, "r8-unorm"}, {2, false, false, false, "rg8-unorm"}, {4, false, false, false, "rgba8-unorm"}, {4, false, false, true, "rgba8-srgb"},
    {4, false, false, false, "bgra8-unorm"}, {4, false, false, true, "bgra8-srgb"},
    {2, false, false, false, "r16-float"}, {4, false, false, false, "rg16-float"}, {8, false, false, false, "rgba16-float"}, {2, false, false, false, "r16-uint"},
    {4, false, false, false, "r32-float"}, {8, false, false, false, "rg32-float"}, {16, false, false, false, "rgba32-float"},
    {4, false, false, false, "r32-uint"}, {8, false, false, false, "rg32-uint"}, {16, false, false, false, "rgba32-uint"},
    {4, false, false, false, "rg11b10-float"}, {4, false, false, false, "rgb10a2-unorm"},
    {4, true, false, false, "d32-float"}, {8, true, false, false, "d32-float-s8"}, {2, true, false, false, "d16-unorm"},
    {8, false, true, true, "bc1-srgb", 4, 4}, {16, false, true, true, "bc3-srgb", 4, 4}, {8, false, true, false, "bc4-unorm", 4, 4}, {16, false, true, false, "bc5-unorm", 4, 4},
    {16, false, true, false, "bc6h-float", 4, 4}, {16, false, true, true, "bc7-srgb", 4, 4},
    {16, false, true, false, "bc7-unorm", 4, 4},
    {2, false, false, false, "r16-unorm"}, {4, false, false, false, "rgba8-uint"},
    {4, false, false, false, "rg16-unorm"}, {8, false, false, false, "rgba16-unorm"},
    {16, false, true, false, "astc-4x4-unorm", 4, 4}, {16, false, true, true, "astc-4x4-srgb", 4, 4}, {16, false, true, false, "astc-5x5-unorm", 5, 5}, {16, false, true, true, "astc-5x5-srgb", 5, 5},
    {16, false, true, false, "astc-6x6-unorm", 6, 6}, {16, false, true, true, "astc-6x6-srgb", 6, 6}, {16, false, true, false, "astc-8x8-unorm", 8, 8}, {16, false, true, true, "astc-8x8-srgb", 8, 8},
    {8, false, true, true, "etc2-rgb8-srgb", 4, 4}, {8, false, true, false, "etc2-rgb8-unorm", 4, 4},
    {16, false, true, true, "etc2-rgba8-srgb", 4, 4}, {16, false, true, false, "etc2-rgba8-unorm", 4, 4},
    {8, false, true, false, "eac-r11-unorm", 4, 4}, {16, false, true, false, "eac-rg11-unorm", 4, 4},
};
static_assert(sizeof(kFormats) / sizeof(kFormats[0]) == static_cast<std::size_t>(Format::Count));
}  // namespace

const FormatInfo& format_info(Format f) noexcept { return kFormats[static_cast<std::size_t>(f) < static_cast<std::size_t>(Format::Count) ? static_cast<std::size_t>(f) : 0]; }
std::uint32_t format_bytes_per_block(Format f) noexcept { return format_info(f).bytes; }
bool format_is_depth(Format f) noexcept { return format_info(f).depth; }
bool format_is_compressed(Format f) noexcept { return format_info(f).compressed; }
bool format_is_integer(Format f) noexcept {
    switch (f) {
        case Format::R16Uint: case Format::R32Uint: case Format::RG32Uint: case Format::RGBA32Uint: case Format::RGBA8Uint: return true;
        case Format::Unknown: case Format::R8Unorm: case Format::RG8Unorm: case Format::RGBA8Unorm: case Format::RGBA8Srgb: case Format::BGRA8Unorm: case Format::BGRA8Srgb:
        case Format::R16Float: case Format::RG16Float: case Format::RGBA16Float: case Format::R32Float: case Format::RG32Float: case Format::RGBA32Float:
        case Format::RG11B10Float: case Format::RGB10A2Unorm: case Format::D32Float: case Format::D32FloatS8: case Format::D16Unorm:
        case Format::BC1Srgb: case Format::BC3Srgb: case Format::BC4Unorm: case Format::BC5Unorm: case Format::BC6HFloat: case Format::BC7Srgb: case Format::BC7Unorm:
        case Format::R16Unorm: case Format::RG16Unorm: case Format::RGBA16Unorm:
        case Format::ASTC4x4Unorm: case Format::ASTC4x4Srgb: case Format::ASTC5x5Unorm: case Format::ASTC5x5Srgb:
        case Format::ASTC6x6Unorm: case Format::ASTC6x6Srgb: case Format::ASTC8x8Unorm: case Format::ASTC8x8Srgb:
        case Format::Etc2Rgb8Srgb: case Format::Etc2Rgb8Unorm: case Format::Etc2Rgba8Srgb: case Format::Etc2Rgba8Unorm:
        case Format::EacR11Unorm: case Format::EacRg11Unorm:
        case Format::Count: return false;
    }
    return false;
}
std::uint32_t format_block_width(Format f) noexcept { return format_info(f).block_w; }
std::uint32_t format_block_height(Format f) noexcept { return format_info(f).block_h; }
bool format_is_astc(Format f) noexcept { return f >= Format::ASTC4x4Unorm && f <= Format::ASTC8x8Srgb; }
bool format_is_etc2(Format f) noexcept { return f >= Format::Etc2Rgb8Srgb && f <= Format::EacRg11Unorm; }
bool format_is_srgb(Format f) noexcept { return format_info(f).srgb; }
std::string_view format_name(Format f) noexcept { return format_info(f).name; }
}  // namespace jage::rhi
