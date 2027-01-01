#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {

// The largest side every image decoder produces, and so every image, texture and atlas reader accepts.
inline constexpr std::uint32_t kMaxImageSide = 16384;

// The platform-neutral texture intermediate: four channels at source resolution in the declared colour space.
enum class PixelFormat : std::uint8_t { RGBA8, RGBA16, RGBA32F };
enum class TextureRole : std::uint8_t { Color, Normal, Roughness, Metallic, Mask, Height, Emissive, Data };

struct Image {
    std::uint32_t width = 0, height = 0;
    PixelFormat format = PixelFormat::RGBA8;
    bool srgb = true;                 // colour data in sRGB; false: linear
    std::uint8_t channels = 4;        // source channel count (1..4); pixels stay 4-channel RGBA
    std::vector<std::uint8_t> pixels; // tightly packed rows, top-down
    [[nodiscard]] std::size_t bytes_per_pixel() const noexcept { return format == PixelFormat::RGBA8 ? 4 : format == PixelFormat::RGBA16 ? 8 : 16; }
    [[nodiscard]] std::size_t row_bytes() const noexcept { return width * bytes_per_pixel(); }
};

// Decoders return false with `error` set; the format is picked by the magic bytes, not the name.
[[nodiscard]] bool decode_image(std::span<const std::uint8_t> bytes, Image& out, std::string& error);
enum class ImageFormat : std::uint8_t { Unknown, Png, Jpeg, Exr, Hdr, Tiff, Bmp, Tga };
// The decoder decode_image picks for `bytes`: by the magic bytes, TGA (which has none) for any other input of 18 bytes or more.
[[nodiscard]] ImageFormat image_format(std::span<const std::uint8_t> bytes) noexcept;
struct ImageHeader {
    std::uint32_t width = 0, height = 0;
    PixelFormat format = PixelFormat::RGBA8;
    std::uint8_t channels = 4;
};
// The size and pixel format decode_image returns, from the header alone and without counting a decode; false where the header is
// truncated, malformed or names what the decoder refuses (then decode to learn them). True does not promise the pixels decode.
[[nodiscard]] bool read_image_header(std::span<const std::uint8_t> bytes, ImageHeader& out);
// The decode_image calls this process made (what a path that must not decode checks).
[[nodiscard]] std::uint64_t images_decoded() noexcept;
[[nodiscard]] bool decode_png(std::span<const std::uint8_t> bytes, Image& out, std::string& error);
// decode_image for a reader of 8-bit pixels (UI images, thumbnails): RGBA8, a 16-bit sample s as round(s * 255 / 65535);
// an EXR, HDR or float TIFF image fails with `error` naming its format
[[nodiscard]] bool decode_image_rgba8(std::span<const std::uint8_t> bytes, Image& out, std::string& error);
// `image` as RGBA8 by the same rule; a float image fails
[[nodiscard]] bool to_rgba8(Image&& image, Image& out, std::string& error);
// decode_image_rgba8 of a file; a file that does not load is one warning under `subsystem` naming it and why
[[nodiscard]] bool load_image_rgba8(const std::string& file, Image& out, std::string_view subsystem);
[[nodiscard]] bool decode_tga(std::span<const std::uint8_t> bytes, Image& out, std::string& error);
[[nodiscard]] bool decode_hdr(std::span<const std::uint8_t> bytes, Image& out, std::string& error);
[[nodiscard]] bool decode_jpeg(std::span<const std::uint8_t> bytes, Image& out, std::string& error);
[[nodiscard]] bool decode_exr(std::span<const std::uint8_t> bytes, Image& out, std::string& error);
// TIFF 6.0: the first image, strips or tiles, uncompressed, PackBits, LZW or Deflate, 8 or 16 bits, gray, RGB or palette with alpha.
[[nodiscard]] bool decode_tiff(std::span<const std::uint8_t> bytes, Image& out, std::string& error);
[[nodiscard]] std::uint32_t tiff_image_count(std::span<const std::uint8_t> bytes);  // 0: not a TIFF
// The first image's Orientation tag (1 when absent, 0: not a TIFF); rows decode as stored whatever it says.
[[nodiscard]] std::uint32_t tiff_orientation(std::span<const std::uint8_t> bytes);
// BMP: the core, info, V2, V3, V4 and V5 headers; 1, 4 and 8 bits through a palette, RLE4 and RLE8, 16, 24 and 32 bits, bit fields.
[[nodiscard]] bool decode_bmp(std::span<const std::uint8_t> bytes, Image& out, std::string& error);
// Encoders for tests, tooling and the intermediate: PNG (rows filtered None, Sub or Up, deflated by zlib_deflate; deterministic), TGA
// raw, HDR RLE-free.
[[nodiscard]] std::vector<std::uint8_t> encode_png(const Image& img);
[[nodiscard]] std::vector<std::uint8_t> encode_jpeg(const Image& img, int quality = 85);  // baseline 4:4:4 JFIF; deterministic under simulation FP policy
[[nodiscard]] std::vector<std::uint8_t> png_rows(const Image& img);  // the filtered scanlines encode_png deflates into its IDAT
[[nodiscard]] std::vector<std::uint8_t> encode_tga(const Image& img);
[[nodiscard]] std::vector<std::uint8_t> encode_hdr(const Image& img);
// OpenEXR scanline, uncompressed half-float RGBA; byte-identical for identical pixels.
[[nodiscard]] std::vector<std::uint8_t> encode_exr(const Image& img);
[[nodiscard]] std::uint16_t half_from_float(float v) noexcept;  // round to nearest even, saturating to infinity

// zlib / deflate (RFC 1950, 1951): own implementation for PNG, EXR and the pack format.
[[nodiscard]] bool inflate(std::span<const std::uint8_t> deflate_stream, std::vector<std::uint8_t>& out, std::string& error, std::size_t max_size = SIZE_MAX);
[[nodiscard]] bool zlib_decompress(std::span<const std::uint8_t> zlib_stream, std::vector<std::uint8_t>& out, std::string& error, std::size_t max_size = SIZE_MAX);  // fails past max_size bytes
[[nodiscard]] std::vector<std::uint8_t> zlib_store(std::span<const std::uint8_t> bytes);  // stored blocks, valid zlib
[[nodiscard]] std::vector<std::uint8_t> zlib_deflate(std::span<const std::uint8_t> bytes);  // fixed Huffman, greedy LZ77; deterministic; other output: a new nonce domain in build/src/pack.cpp
[[nodiscard]] std::vector<std::uint8_t> deflate_small(std::span<const std::uint8_t> bytes);  // a raw deflate stream for archives: lazy LZ77, dynamic Huffman blocks; slower and smaller, deterministic
[[nodiscard]] std::uint32_t crc32(std::span<const std::uint8_t> bytes, std::uint32_t seed = 0) noexcept;
[[nodiscard]] std::uint32_t adler32(std::span<const std::uint8_t> bytes) noexcept;

// The intermediate on disk: "JAGEIMG1" + header + pixels.
[[nodiscard]] std::vector<std::uint8_t> serialize_image(const Image& img, TextureRole role);
[[nodiscard]] bool deserialize_image(std::span<const std::uint8_t> bytes, Image& out, TextureRole& role);
// The same image without its pixels, from the first kStoredImageHead bytes of a file of `file_bytes`; false where deserialize_image refuses it.
inline constexpr std::size_t kStoredImageHead = 28;
[[nodiscard]] bool stored_image_shape(std::span<const std::uint8_t> head, std::uint64_t file_bytes, Image& out, TextureRole& role);
// What shows for a texture that is missing, failed to import or is still importing: a magenta and black checker for colour, a flat normal, mid grey for data.
[[nodiscard]] Image placeholder_image(TextureRole role);
// The role a file name says, by the table in texture_names.hpp; colour for a name without an ending of it.
[[nodiscard]] TextureRole detect_role(std::string_view filename) noexcept;
[[nodiscard]] std::string_view role_name(TextureRole r) noexcept;
[[nodiscard]] bool parse_role(std::string_view name, TextureRole& out) noexcept;
// Conversions
void convert(const Image& in, PixelFormat format, Image& out);
// the sRGB transfer function of IEC 61966-2-1 and its inverse, unclamped: values above 1 continue the curve
[[nodiscard]] float srgb_to_linear(float v) noexcept;
[[nodiscard]] float linear_to_srgb(float v) noexcept;

}  // namespace jage::assets

JAGE_FP_STRICT_END
