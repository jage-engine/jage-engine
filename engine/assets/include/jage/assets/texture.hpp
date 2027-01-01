#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {

// The colour space follows the effective role unless the manifest overrides it.
struct TextureColour { TextureRole role; bool srgb; };
[[nodiscard]] TextureColour texture_colour(std::string_view path, const core::json::Value& settings, bool floating_point);
[[nodiscard]] bool validate_texture_setting(const Database& db, const AssetRecord& record, std::string_view field, const core::json::Value& next, std::string& error);

// How an image holds a cube (import setting "cube_mapping"): Auto picks the layout from the aspect ratio, a panorama where none fits.
enum class CubeMapping : std::uint8_t { None = 0, Spheremap = 1, Cylindrical = 2, FullCubemap = 5, Auto = 6 };
[[nodiscard]] bool parse_cube_mapping(std::string_view name, CubeMapping& out) noexcept;  // "auto", "spheremap", "cylindrical", "full"
[[nodiscard]] std::string_view cube_mapping_name(CubeMapping m) noexcept;
// False with the reason where a full cube map's image has no layout of six faces.
[[nodiscard]] bool cube_mapping_fits(CubeMapping mapping, std::uint32_t width, std::uint32_t height, std::string& error);
// The six faces (+X, -X, +Y, -Y, +Z, -Z, the GPU's cube convention, rows top-down); block layouts copy pixels.
[[nodiscard]] bool cube_faces(const Image& src, CubeMapping mapping, std::array<Image, 6>& faces, std::string& error);

// The texture's sampler wrap modes (below) also set the mip filter's edges.
enum class TextureFilter : std::uint8_t { Point = 0, Bilinear = 1, Trilinear = 2 };
enum class TextureWrap : std::uint8_t { Repeat = 0, Clamp = 1, Mirror = 2, MirrorOnce = 3 };

// The mip chain's generation (manual chapter 10, "Mip chains"): the import's mipmap settings read as intent.
struct MipSettings {
    bool enabled = true;
    bool preserve_coverage = false;
    float alpha_cutoff = 0.5f;          // a texel passes the alpha test when its alpha is above it
    std::uint8_t coverage_channel = 3;  // the channel the alpha test reads, 0 red to 3 alpha
    bool border = false;
    bool fade_out = false;
    std::uint32_t fade_start = 1, fade_end = 3;  // mip levels: fading begins at the start, is complete at the end
    bool renormalize = true;            // normal maps: every level's vectors back to unit length
    bool alpha_transparency = false;    // alpha is coverage: colour filtered weighted by alpha
    // the filter's edges, the sampler's wrap modes (import keys "wrap_u", "wrap_v"); Replicate Border clamps
    TextureWrap edge_u = TextureWrap::Repeat, edge_v = TextureWrap::Repeat;
    bool pixels = false;                // pixel art: a smaller level picks one of four texels and filters nothing
    bool operator==(const MipSettings&) const = default;
};
// The settings from an asset's import settings (keys in manual chapter 10); false with `error` on a wrong type or value.
[[nodiscard]] bool parse_mip_settings(const core::json::Value& import_settings, MipSettings& out, std::string& error);
// The editor includes defaults, the cache omits them.
void write_mip_settings(const MipSettings& settings, core::json::Object& import_settings, bool include_defaults = false);

// The sampler state of a texture (manual chapter 10, "Sampler settings").
struct SamplerSettings {
    TextureFilter filter = TextureFilter::Bilinear;
    std::uint32_t aniso = 1;
    float mip_bias = 0;
    TextureWrap wrap_u = TextureWrap::Repeat, wrap_v = TextureWrap::Repeat, wrap_w = TextureWrap::Repeat;
    bool operator==(const SamplerSettings&) const = default;
};
// The project-wide rule over every texture's Aniso Level.
enum class AnisotropicFiltering : std::uint8_t { Disable = 0, Enable = 1, ForceEnable = 2 };
[[nodiscard]] bool parse_anisotropic_filtering(std::string_view name, AnisotropicFiltering& out) noexcept;  // "disable", "enable", "force"
[[nodiscard]] std::string_view anisotropic_filtering_name(AnisotropicFiltering a) noexcept;
// The anisotropy the GPU sampler takes (1: none), by the project-wide rule (manual chapter 10, "Sampler settings").
[[nodiscard]] std::uint32_t effective_anisotropy(const SamplerSettings& s, AnisotropicFiltering mode) noexcept;
// The settings from an asset's import settings (keys in manual chapter 10); false with `error` on a wrong type or value.
[[nodiscard]] bool parse_sampler_settings(const core::json::Value& import_settings, SamplerSettings& out, std::string& error);
// The editor includes defaults, the cache omits them.
void write_sampler_settings(const SamplerSettings& settings, core::json::Object& import_settings, bool include_defaults = false);
// Where the alpha comes from; import settings key "alpha_source" ("none", "grayscale"; absent: the source's alpha).
enum class AlphaSource : std::uint8_t { Input = 0, None = 1, GrayScale = 2 };
[[nodiscard]] bool parse_alpha_source(const core::json::Value& import_settings, AlphaSource& out, std::string& error);
void write_alpha_source(AlphaSource source, core::json::Object& import_settings);
// applies the source to an RGBA8 image (other formats are left as they are)
void apply_alpha_source(Image& img, AlphaSource source) noexcept;
// How a texture's pixels come out of its file (manual 10, "The pixels of a texture"); the file stays as it is.
struct PixelSettings {
    AlphaSource alpha = AlphaSource::Input;
    std::string alpha_map;    // "alpha_map": a file beside the picture or below its folder, its red becomes the alpha
    bool green_down = false;  // "normal_green": "down" for a normal map whose green points to the lower edge
};
[[nodiscard]] bool parse_pixel_settings(std::string_view path, const core::json::Value& import_settings, PixelSettings& out, std::string& error);
// The pixels are more than the file's own with its alpha source: a texture set, an alpha_map, a turned green.
[[nodiscard]] bool pixels_composed(std::string_view path, const PixelSettings& settings) noexcept;
// Another file the pixels come from, relative to the texture's folder. Not `content`: only whether it is there counts.
struct PixelFile { std::string file; bool content = true, present = false; core::Sha256 hash; };
// The pixels of the texture file `file` whose bytes are `bytes`: every reader that goes past the import takes this one.
[[nodiscard]] bool decode_texture_pixels(const std::string& file, std::span<const std::uint8_t> bytes, const PixelSettings& settings, Image& out, std::string& error, std::vector<PixelFile>* files = nullptr);
// The same for a texture of the project with the settings of its entry, from its files; settings that do not read count as none.
[[nodiscard]] bool read_texture_pixels(const Database& db, std::string_view path, Image& out, std::string& error);
// What stands for the pixels in a key: the source's hash, of composed pixels their own.
[[nodiscard]] core::Sha256 pixels_hash(const Image& image);
[[nodiscard]] core::Sha256 pixels_hash(const AssetRecord& record);
[[nodiscard]] std::string_view texture_filter_name(TextureFilter f) noexcept;
[[nodiscard]] std::string_view texture_wrap_name(TextureWrap w) noexcept;

// The author's compression intent per platform: Max Size and Compression.
enum class TextureCompression : std::uint8_t { Normal = 0, None = 1, High = 2, Low = 3 };
[[nodiscard]] bool parse_texture_compression(std::string_view name, TextureCompression& out) noexcept;  // "normal", "none", "high", "low"
[[nodiscard]] std::string_view texture_compression_name(TextureCompression c) noexcept;
struct TexturePlatformSettings {
    std::uint32_t max_size = 0;  // 0: the source's size; otherwise the largest mip at most this (halving)
    TextureCompression compression = TextureCompression::Normal;
    bool operator==(const TexturePlatformSettings&) const = default;
};
struct TextureFormatSettings {
    TexturePlatformSettings all;
    std::vector<std::pair<std::string, TexturePlatformSettings>> profiles;  // overrides by profile name, sorted
    [[nodiscard]] TexturePlatformSettings for_profile(std::string_view profile) const;
    bool operator==(const TextureFormatSettings&) const = default;
};
// Import keys "max_size" (0..16384), "compression" and per-profile "platforms"; absent keys keep the defaults.
[[nodiscard]] bool parse_format_settings(const core::json::Value& import_settings, TextureFormatSettings& out, std::string& error);
void write_format_settings(const TextureFormatSettings& settings, core::json::Object& import_settings);

// JAGE's format table, data per platform profile and role (manual chapter 10): the format at Normal, High and Low compression,
// at Low for an opaque image, uncompressed, and for a floating-point source; `max_size` is the profile's cap (0 none).
struct TextureFormatRule {
    std::string_view profile;
    TextureRole role;
    rhi::Format format, high, low, low_opaque, uncompressed, hdr;
    std::uint32_t max_size;
};
[[nodiscard]] std::span<const TextureFormatRule> texture_format_table() noexcept;
// The row of a profile and role; an unknown profile takes the desktop rows.
[[nodiscard]] const TextureFormatRule& texture_format_rule(std::string_view profile, TextureRole role) noexcept;
// True where the target depends on the image's opacity: Low compression, or an ETC2 row with an RGB form for opaque images.
[[nodiscard]] bool texture_target_reads_opacity(std::string_view profile, TextureRole role, TextureCompression compression) noexcept;

struct TextureTarget {
    rhi::Format format = rhi::Format::BC7Srgb;
    MipSettings mips;               // mips.enabled false: mip 0 only
    std::uint32_t max_size = 0;   // 0: source resolution; otherwise the largest mip is clamped
    int quality = 1;              // the encoders' ladder: 0 fast (Low), 1 default (Normal), 2 high (High)
    CubeMapping cube = CubeMapping::None;  // None: a 2D texture; otherwise six faces from the mapping
    bool rgb_normal = false;      // an ASTC normal map whose readers take x, y and z: encoded with blue kept, not in the two-channel layout
};
// The format table's Normal row for a role on a platform profile with the profile's cap.
[[nodiscard]] TextureTarget default_target(TextureRole role, PixelFormat source, std::string_view profile, std::uint8_t channels = 4) noexcept;
// The target of an image on a profile from its import settings; the smaller of the profile's cap and Max Size wins.
[[nodiscard]] TextureTarget texture_target(const Image& img, TextureRole role, std::string_view profile, const TextureFormatSettings& format, const MipSettings& mips) noexcept;
// The same target from indexed metadata alone (pixel format, opacity, channels) without decoding the source image.
[[nodiscard]] TextureTarget texture_target_for_metadata(PixelFormat source, bool is_opaque, TextureRole role, std::string_view profile, const TextureFormatSettings& format, const MipSettings& mips, std::uint8_t channels = 4, bool srgb = true) noexcept;
// Narrowest 16-bit UNORM RHI format for `channels` active channels (1: R16Unorm, 2: RG16Unorm, 3 or 4: RGBA16Unorm).
[[nodiscard]] rhi::Format unorm16_format_for_channels(std::uint8_t channels) noexcept;
// The linear twin of an sRGB colour format (RGBA8, BC7, ASTC); any other format as it is.
[[nodiscard]] rhi::Format linear_colour_format(rhi::Format format) noexcept;
// Narrowest 16-bit UNORM format for a 16-bit linear data map (compression none, Height or Data); otherwise `format`.
[[nodiscard]] rhi::Format texture_precision_format(PixelFormat source, TextureRole role, bool srgb, TextureCompression compression, rhi::Format format, std::uint8_t channels = 4, bool rgb_normal = false) noexcept;
// True when every pixel in `img` has full alpha (1.0 / 255 / 65535).
[[nodiscard]] bool image_is_opaque(const Image& img) noexcept;

// The GPU-ready container "JAGETEX3" the RHI consumes (manual 10, "Texture container").
[[nodiscard]] constexpr std::uint32_t mip_skip_at(std::uint32_t limit, std::uint32_t width, std::uint32_t height, std::uint32_t mips) noexcept {
    std::uint32_t skip = 0;
    while (skip < limit && skip + 1 < mips && width >= 8 && height >= 8) { ++skip; width >>= 1; height >>= 1; }
    return skip;
}

struct TextureMip { std::uint32_t width = 0, height = 0; std::vector<std::uint8_t> bytes; };
struct TextureBlob {
    rhi::Format format = rhi::Format::RGBA8Unorm;
    std::uint32_t width = 0, height = 0;
    bool srgb = false;
    std::uint32_t faces = 1;          // 6: a cube texture; `mips` holds every face's chain, face after face
    std::vector<TextureMip> mips;
    float mean[4] = {1, 1, 1, 1};     // the top mip's mean linear colour (texture_mean); white without one
    bool has_mean = false;            // false: a producer that keeps no mean
    std::uint32_t header_bytes = 52;    // of the file it came from
};
struct TextureHead {
    std::uint32_t header_bytes = 52;
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint64_t> sizes;
    std::string file;
    std::vector<TextureMip> local;
    bool srgb = false;
    rhi::Format format = rhi::Format::Unknown;
    std::function<bool(std::uint64_t, std::size_t, std::vector<std::uint8_t>&, std::string&)> read;
    [[nodiscard]] std::uint64_t offset(std::size_t level) const noexcept {
        std::uint64_t pos = header_bytes + 12 * sizes.size();
        for (std::size_t i = 0; i < level; ++i) pos += sizes[i];
        return pos;
    }
};
// The mean linear colour of top mips: sRGB decoded, summed in double in row order (images in the order given), stored as float.
// Same bytes on every machine; an empty span or images without texels give white.
void texture_mean(std::span<const Image> tops, float (&out)[4]);
// The same for one image of tightly packed RGBA8 texels.
void texture_mean_rgba8(std::span<const std::uint8_t> rgba, bool srgb, float (&out)[4]);
[[nodiscard]] std::vector<std::uint8_t> serialize_texture(const TextureBlob& blob);
[[nodiscard]] bool deserialize_texture(std::span<const std::uint8_t> bytes, TextureBlob& out);
// The rules deserialize_texture holds a blob to: 1 or 6 faces, at most 16 mips a face, whole chains per face; a mip's sides
// from 1 to kMaxImageSide and at least the bytes its format and size need.
[[nodiscard]] bool texture_faces_valid(std::uint32_t faces, std::size_t mips) noexcept;
[[nodiscard]] bool texture_mip_valid(rhi::Format format, std::uint32_t width, std::uint32_t height, std::uint64_t bytes) noexcept;

// Mip chain per the settings by JAGE's own deterministic methods (manual chapter 10, "Mip chains").
enum class MipBuildCause : std::uint8_t { Other = 0, AssetBind = 1, Derivation = 2, RuntimeTexture = 3, Terrain = 4, Water = 5 };
struct MipBuildStats {
    std::uint64_t asset_bind = 0, derivation = 0, runtime_texture = 0, terrain = 0, water = 0, other = 0;
    [[nodiscard]] std::uint64_t engine_total() const noexcept { return asset_bind + derivation + terrain + water + other; }
    [[nodiscard]] std::uint64_t total() const noexcept { return engine_total() + runtime_texture; }
    [[nodiscard]] MipBuildStats operator-(const MipBuildStats& b) const noexcept {
        return {asset_bind - b.asset_bind, derivation - b.derivation, runtime_texture - b.runtime_texture, terrain - b.terrain, water - b.water, other - b.other};
    }
};
class MipBuildScope {
public:
    explicit MipBuildScope(MipBuildCause cause) noexcept;
    ~MipBuildScope() noexcept;
    MipBuildScope(const MipBuildScope&) = delete;
    MipBuildScope& operator=(const MipBuildScope&) = delete;
private:
    MipBuildCause previous_;
};
[[nodiscard]] MipBuildStats mip_build_stats() noexcept;
[[nodiscard]] std::vector<Image> build_mips(const Image& base, TextureRole role, std::uint32_t max_size, const MipSettings& settings = {});
// The fraction of texels whose alpha is above `cutoff` (an alpha test passes them).
[[nodiscard]] double alpha_coverage(const Image& img, float cutoff, std::uint8_t channel = 3) noexcept;
// Encodes one image into a format; RGBA8/RGBA16F/RGBA32F are copies or conversions.
[[nodiscard]] bool encode_texture(const Image& img, TextureRole role, rhi::Format format, int quality, std::vector<std::uint8_t>& out, std::string& error);
// Decodes a block-compressed mip back to RGBA8 (or RGBA32F for BC6H): the editor preview, a built game's CPU readers, the tests and a device without the format.
[[nodiscard]] bool decode_texture(rhi::Format format, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> bytes, Image& out, std::string& error);

// The formats decode_texture reads; a block profile plans only these (test derivedtextures.every_planned_format_decodes).
[[nodiscard]] bool texture_format_decodable(rhi::Format format) noexcept;
// Largest less smallest value (0 to 1) of a channel in the first level of at most 64 texels a side; 1 where nothing decodes it.
[[nodiscard]] float channel_span(const TextureBlob& blob, std::size_t channel);

// ASTC (manual chapter 10, "ASTC"): encoded by Arm's astcenc in editor and bake binaries, decoded by JAGE's own decoder everywhere.
inline constexpr std::string_view kAstcEncoderRelease = "5.7.1";
constexpr std::uint32_t kAstcEncoderVersion = 2;  // JAGE's use of it: channel layouts, presets, weights; bump when the encoded bytes change
// Arm's astcenc behind JAGE's interface, in jage_assets_astc: `jage` (editor and bake) and the tests link it, a player never does.
struct AstcEncoder {
    bool (*encode)(const Image& rgba8, TextureRole role, rhi::Format format, int quality, std::vector<std::uint8_t>& out, std::string& error);
    bool (*decode_reference)(rhi::Format format, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> bytes, Image& out, std::string& error);
    bool (*valid_blocks)(rhi::Format format, std::span<const std::uint8_t> blocks, std::vector<std::uint8_t>& valid);
};
void register_astc_encoder(const AstcEncoder* encoder) noexcept;
[[nodiscard]] bool astc_encoder_available() noexcept;
// RGBA8 into `format`'s blocks: normals x and y in red and green, the single-channel roles in red, green and blue; quality 0..2 is astcenc's fast, medium, thorough.
[[nodiscard]] bool encode_astc(const Image& rgba8, TextureRole role, rhi::Format format, int quality, std::vector<std::uint8_t>& out, std::string& error);
// One 16-byte block of a 2D LDR footprint to `block_w` x `block_h` RGBA8 texels; an invalid or HDR block reads as the error colour magenta.
void decode_astc_block(const std::uint8_t* in16, std::uint32_t block_w, std::uint32_t block_h, bool srgb, std::uint8_t* rgba);
// astcenc's own decode and block check, for the tests (false in a binary without the encoder).
[[nodiscard]] bool decode_astc_reference(rhi::Format format, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> bytes, Image& out, std::string& error);
[[nodiscard]] bool astc_reference_valid_blocks(rhi::Format format, std::span<const std::uint8_t> blocks, std::vector<std::uint8_t>& valid);
// The mean and largest angle in degrees between two normal maps' x and y with z rebuilt (the BC5 and ASTC contract), RGBA8.
struct NormalError { double mean_degrees = 0, max_degrees = 0; };
[[nodiscard]] NormalError normal_angular_error(const Image& a, const Image& b) noexcept;

// The image of an imported texture asset, or its role's placeholder while the asset is missing, failed or still imports; true: the real image.
[[nodiscard]] bool read_texture_image(const Database& db, AssetId id, Image& out, TextureRole& role);

// The derivation through the cache: key = intermediate hash, encoder version, target.
constexpr std::uint32_t kTextureEncoderVersion = 6;  // shared by all texture formats
constexpr std::uint32_t kBc6hEncoderVersion = 1;  // zero selects the key of a pack made with per-channel clipping
constexpr std::uint32_t kCubeFacesVersion = 2;  // the faces' own: bump when cube_faces gives other texels, 2D keys stay
constexpr std::uint32_t kEtc2EncoderVersion = 1;  // the ETC2 and EAC encoder's own: bump when its bytes change, the other formats' keys stay
constexpr std::uint32_t kTextureImporterVersion = 10;  // bump when texture import output or metadata changes
[[nodiscard]] core::Sha256 texture_derivation_key(const core::Sha256& intermediate_hash, const TextureTarget& target, std::uint32_t encoder_version = kTextureEncoderVersion,
                                                  TextureRole role = TextureRole::Color, std::uint32_t bc6h_version = kBc6hEncoderVersion);
[[nodiscard]] bool derive_texture(DerivationCache& cache, const Image& intermediate, TextureRole role, const core::Sha256& intermediate_hash, const TextureTarget& target, TextureBlob& out, std::string& error);

// Block codec helpers exposed for the tests and tooling.
void encode_bc1_block(const std::uint8_t* rgba /*16 px*/, std::uint8_t* out8, int quality);
void encode_bc4_block(const std::uint8_t* values /*16*/, std::uint8_t* out8);
// BC4 sentinel encoder for impostor depth: code 0 stays exact 0, covered codes 1..255 stay >= 1.
void encode_bc4_sentinel_block(const std::uint8_t* values /*16*/, std::uint8_t* out8);
[[nodiscard]] bool encode_bc4_sentinel(const Image& src, std::vector<std::uint8_t>& out, std::string& error);
void encode_bc7_block(const std::uint8_t* rgba, std::uint8_t* out16, int quality);
void encode_bc6h_block(const float* rgb /*16 * 3*/, std::uint8_t* out16);
void decode_bc1_block(const std::uint8_t* in8, std::uint8_t* rgba);
void decode_bc4_block(const std::uint8_t* in8, std::uint8_t* values);
void decode_bc7_block(const std::uint8_t* in16, std::uint8_t* rgba);
void decode_bc6h_block(const std::uint8_t* in16, float* rgb);
void encode_etc2_rgb_block(const std::uint8_t* rgba /*16 px*/, std::uint8_t* out8, int quality);
void decode_etc2_rgb_block(const std::uint8_t* in8, std::uint8_t* rgba);
void encode_etc2_rgba_block(const std::uint8_t* rgba /*16 px*/, std::uint8_t* out16, int quality);
void decode_etc2_rgba_block(const std::uint8_t* in16, std::uint8_t* rgba);
void encode_eac_r11_block(const std::uint8_t* values /*16*/, std::uint8_t* out8, int quality);
void decode_eac_r11_block(const std::uint8_t* in8, std::uint8_t* values);
[[nodiscard]] int run_texture_decode_bench(std::span<const std::string_view> args);
[[nodiscard]] int run_texture_decode_bench_captured(std::span<const std::string_view> args, std::string& output);
[[nodiscard]] std::vector<std::uint8_t> decode_bench_fallback_astc_blocks(rhi::Format format, std::uint32_t w, std::uint32_t h);
[[nodiscard]] double psnr(const Image& a, const Image& b) noexcept;  // RGB, dB

}  // namespace jage::assets

JAGE_FP_STRICT_END
