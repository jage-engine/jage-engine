#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Octahedral impostors baked on the CPU into three atlases; deterministic (manual chapter 15, "Impostors").
namespace jage::assets {

// Hemisphere covers the views above the horizon (hemi-octahedral), Sphere every direction (full octahedral).
enum class ImpostorLayout : std::uint8_t { Hemisphere = 0, Sphere = 1 };

struct ImpostorSettings {
    ImpostorLayout layout = ImpostorLayout::Hemisphere;
    std::uint32_t frames = 12;       // frames per side of the view grid (2..32); the grid holds frames * frames views
    std::uint32_t frame_size = 128;  // texels per frame side, a power of two (16..1024); the atlases are frames * frame_size square
    std::uint32_t supersample = 2;   // samples per texel side (1..4)
    [[nodiscard]] bool operator==(const ImpostorSettings&) const noexcept = default;
};
[[nodiscard]] bool valid_impostor_settings(const ImpostorSettings& s, std::string& error);
[[nodiscard]] std::string_view impostor_layout_name(ImpostorLayout layout) noexcept;  // "hemisphere", "sphere"
[[nodiscard]] bool parse_impostor_layout(std::string_view name, ImpostorLayout& out) noexcept;

// A part's material as the bake reads it: RGBA8 images (empty: none), base and emission sRGB, the rest linear.
struct ImpostorSurface {
    float base_color[4] = {1, 1, 1, 1};
    float tiling_offset[4] = {1, 1, 0, 0};  // _BaseMap_ST, applied to every map as Lit does, in uv with v from the bottom (impostor_material_uv)
    Image base_map, metallic_gloss_map, occlusion_map, normal_map, parallax_map, emission_map;
    float metallic = 0, smoothness = 0.5f, occlusion_strength = 1, normal_scale = 1, parallax = 0.005f;
    float parallax_bias = 1;  // _ParallaxBias (lit.slang's parallax_uv)
    float parallax_surface = 0.5f, parallax_ratio = 1;  // _ParallaxSurface, _ParallaxRatio
    std::uint8_t parallax_channel = 1;  // of parallax_map: green, or the blue of the metallic map (_HeightFromMask)
    bool flip_back_normals = true;  // _FlipBackNormals: a double-sided back face shades with the flipped normal, as lit.slang
    bool alpha_clip = false;
    float cutoff = 0.5f;
    bool double_sided = false;
    bool takes_snow = true;  // the material's lying_snow (manual 38, "Lying snow"): a far-field proxy keeps it per vertex
    bool takes_rain = true;  // whether the rain wets it (its rain_wetness), kept the same way
    bool smoothness_from_albedo_alpha = false;  // _SMOOTHNESS_TEXTURE_ALBEDO_CHANNEL_A
    // _SPECULAR_SETUP, converted to the atlases' metallic workflow.
    bool specular_workflow = false;
    float specular_color[3] = {0.2f, 0.2f, 0.2f};  // _SpecColor (times _SpecGlossMap where there is one)
    // detail maps (_DETAIL_MULX2, _DETAIL_SCALED with `detail_scaled`): albedo and normal blended by the mask's alpha
    bool detail = false, detail_scaled = false;
    Image detail_albedo_map, detail_normal_map, detail_mask;
    float detail_albedo_scale = 1, detail_normal_scale = 1;
    float detail_tiling_offset[4] = {1, 1, 0, 0};  // _DetailAlbedoMap_ST, on top of the base map's uv as Lit applies it
    float wind[3] = {0, 0, 1};  // Lit wind sway (_WindSway, _WindFrequency, _WindHeight)
    // emission: the emission map (sRGB, white when absent) times this (linear _EmissionColor times its strength); 0: none
    float emission[3] = {0, 0, 0};
    // Each map's sampler state (manual chapter 10, "Sampler settings"); the bake ignores the anisotropy.
    SamplerSettings base_sampler, metallic_gloss_sampler, occlusion_sampler, normal_sampler, parallax_sampler, emission_sampler, detail_albedo_sampler, detail_normal_sampler, detail_mask_sampler;
    MipSettings mips[9];  // each map's mip chain, in the samplers' order (manual chapter 10, "Mip chains")
};
struct ImpostorPart {
    MeshPrimitive mesh;  // positions, normals (face normals when empty), uv0, tangents for normal and parallax maps, vertex colours
    ImpostorSurface surface;
};

// Cropped or square atlases: albedo (sRGB+coverage), normal (xyz+occlusion), depth (R8 sentinel: 0 empty, 1..255 depth), half-size surface (metallic, smoothness, T, v), optional emission.
struct ImpostorBlob {
    ImpostorSettings settings;
    float center[3] = {0, 0, 0};
    float radius = 0;
    std::uint32_t frame_width = 0, frame_height = 0;  // multiples of a quarter of settings.frame_size
    std::uint32_t atlas_width = 0, atlas_height = 0;  // frames * frame_width, frames * frame_height
    std::uint32_t atlas_size = 0;                     // max(atlas_width, atlas_height)
    std::uint32_t covered_texels = 0;
    float emission_scale = 0;  // the largest emission channel (linear); 0 without emission
    float transmission_tint[3] = {0, 0, 0};
    float transmission_scale = 0;
    float translucency[5] = {0, 0, 0, 0, 0};  // distortion, scattering, direct, ambient, shadow_strength; scattering -1: a leaf target's light, distortion its distance
    float terrain_blend[4] = {0, 0, 0, 0};    // height, falloff, up, noise
    float sky_share[4] = {0, 0, 0, 0};        // the indirect light a graph adds on its own over albedo (times transmission, where there is any), -1 from behind the normal or 1
    float wind[3] = {0, 0, 0};                // sway, frequency, height
    float away = 0;       // the share of its surfaces whose normal leans away from the viewer: 0 where back faces turn theirs
    float cutoff = 0.5f;  // one sample a pixel: above it a texel draws, so that the drawn area is the captured coverage
    float specular_f0[3] = {-1.0f, 0.0f, 0.0f};  // dielectric F0 (<0: metallic 0.04)
    float tree_wind[8] = {0, 0, 0, 0, 0, 0, 0, 0};  // forest, matrices, w0, height, crown_os.xyz, anchored
    std::vector<std::uint8_t> albedo, normal, depth, surface, emission;
};

[[nodiscard]] bool valid_impostor_frame_dims(const ImpostorSettings& s, std::uint32_t frame_width, std::uint32_t frame_height) noexcept;
// Tight quarter-step frame crop about the bounding sphere centre; preserves texel size and bake rays.
void impostor_frame_crop(std::span<const ImpostorPart> parts, const ImpostorSettings& settings, const float center[3], float radius, std::uint32_t& frame_width, std::uint32_t& frame_height);
// Finalises raw full-res channels: computes strict depth-grid visibility, builds half-size surface, and dilates all non-depth atlases.
void impostor_finalize_atlases(ImpostorBlob& blob, std::span<const std::uint8_t> full_surface_rgba);

// Bakes the parts; false with `error` when the inputs are unusable; `issues` names what the impostor does not carry.
// `go_on`: asked by the workers before each frame; false stops the bake.
[[nodiscard]] bool bake_impostor(std::span<const ImpostorPart> parts, const ImpostorSettings& settings, ImpostorBlob& out, std::string& error, std::vector<std::string>* issues = nullptr, const std::function<bool()>& go_on = {});
// "JAGEIMP4": settings, bounds, header fields, atlases; byte-identical for identical bakes.
[[nodiscard]] std::vector<std::uint8_t> serialize_impostor(const ImpostorBlob& blob);
[[nodiscard]] bool deserialize_impostor(std::span<const std::uint8_t> bytes, ImpostorBlob& out);
// The atlases deserialize_impostor accepts: full albedo/normal/depth/(optional emission), half-size surface.
[[nodiscard]] bool impostor_atlases_valid(const ImpostorBlob& blob) noexcept;
// The atlases as images (albedo and emission sRGB, the others linear; depth expanded to RGBA8); `emission` stays empty without emission.
void impostor_images(const ImpostorBlob& blob, Image& albedo, Image& normal, Image& depth, Image& surface, Image& emission);

// The GPU encoding of a bake on the texture ladder (manual chapter 15); default_target's max_size refuses a larger atlas.
struct ImpostorTextures {
    TextureBlob albedo, normal, depth, surface, emission;  // emission: layer 1 of albedo array, empty when absent
};
// Metadata carried by a packed impostor ("JAGEIMT4"): everything Renderer::add_impostor needs without the raw atlases.
struct ImpostorHeader {
    ImpostorSettings settings;
    float center[3] = {0, 0, 0};
    float radius = 0;
    std::uint32_t frame_width = 0, frame_height = 0;
    std::uint32_t atlas_width = 0, atlas_height = 0;
    std::uint32_t atlas_size = 0;
    std::uint32_t covered_texels = 0;
    float emission_scale = 0;
    float transmission_tint[3] = {0, 0, 0};
    float transmission_scale = 0;
    float translucency[5] = {0, 0, 0, 0, 0};
    float terrain_blend[4] = {0, 0, 0, 0};
    float sky_share[4] = {0, 0, 0, 0};
    float wind[3] = {0, 0, 0};
    float away = 0;
    float cutoff = 0.5f;
    float specular_f0[3] = {-1.0f, 0.0f, 0.0f};
    float tree_wind[8] = {0, 0, 0, 0, 0, 0, 0, 0};
};
struct PackedImpostor {
    ImpostorHeader header;
    ImpostorTextures textures;
};
[[nodiscard]] ImpostorHeader impostor_header(const ImpostorBlob& blob) noexcept;
[[nodiscard]] ImpostorBlob impostor_blob_from_header(const ImpostorHeader& header) noexcept;
[[nodiscard]] bool encode_impostor_textures(const ImpostorBlob& blob, std::string_view profile, ImpostorTextures& out, std::string& error);
[[nodiscard]] std::vector<std::uint8_t> serialize_impostor_textures(const ImpostorTextures& t);
[[nodiscard]] bool deserialize_impostor_textures(std::span<const std::uint8_t> bytes, ImpostorTextures& out);
// "JAGEIMT4": ImpostorHeader + encoded ImpostorTextures; what client builds pack and load directly without JAGEIMP4.
[[nodiscard]] std::vector<std::uint8_t> serialize_packed_impostor(const PackedImpostor& p);
[[nodiscard]] bool deserialize_packed_impostor(std::span<const std::uint8_t> bytes, PackedImpostor& out, std::string* error = nullptr);
// What deserialize_impostor_textures holds the set to beside each texture's own rules: albedo, normal, depth and surface carry mips.
[[nodiscard]] bool impostor_textures_complete(const ImpostorTextures& t) noexcept;
[[nodiscard]] std::uint64_t impostor_texture_bytes(const ImpostorTextures& t) noexcept;  // every mip of every atlas
constexpr std::uint32_t kImpostorTextureVersion = 5;  // bumped when the encoded bytes change (the pinned texture hashes); independent of kTextureEncoderVersion
// Key: the bake's derivation key (impostor_derivation_key, which decides the blob), kImpostorTextureVersion and the profile's ladder.
[[nodiscard]] core::Sha256 impostor_texture_key(const core::Sha256& bake_key, std::string_view profile);
[[nodiscard]] bool derive_impostor_textures(DerivationCache& cache, const ImpostorBlob& blob, const core::Sha256& bake_key, std::string_view profile, ImpostorTextures& out, std::string& error, bool* produced = nullptr);

// Key: the caller's hash of every source, the settings and the encoder version; `produced` reports a cache miss.
constexpr std::uint32_t kImpostorEncoderVersion = 10;  // bump when the baked bytes change
[[nodiscard]] core::Sha256 impostor_derivation_key(const core::Sha256& sources_hash, const ImpostorSettings& settings);
// Packed JAGEIMT4 cache key: bake derivation key, bake and texture encoder versions, and the profile's texture ladder.
[[nodiscard]] core::Sha256 impostor_packed_key(const core::Sha256& bake_key, std::string_view profile,
                                               std::uint32_t encoder_version = kImpostorEncoderVersion,
                                               std::uint32_t texture_version = kImpostorTextureVersion);
[[nodiscard]] bool derive_packed_impostor(DerivationCache& cache, const core::Sha256& packed_key,
                                          const std::function<bool(PackedImpostor&, std::string&)>& produce,
                                          PackedImpostor& out, std::string& error, bool* produced = nullptr);
[[nodiscard]] bool derive_impostor(DerivationCache& cache, std::span<const ImpostorPart> parts, const core::Sha256& sources_hash, const ImpostorSettings& settings, ImpostorBlob& out, std::string& error, bool* produced = nullptr, std::vector<std::string>* issues = nullptr);
// The same, with `prepare` run inside the producer before the bake (the parts' surfaces loaded only when the cache does not answer).
[[nodiscard]] bool derive_impostor(DerivationCache& cache, std::span<const ImpostorPart> parts, const core::Sha256& sources_hash, const ImpostorSettings& settings, const std::function<bool(std::string&)>& prepare, ImpostorBlob& out, std::string& error, bool* produced = nullptr, std::vector<std::string>* issues = nullptr);

// A part's surface sampled with the bake's material model (manual 15, "Far-field proxies"): k x k pieces of at most `spacing` per
// triangle, a sample at each centroid with the maps at that level of detail and the shaded normal; alpha-clipped samples left out.
struct SurfaceSample {
    std::uint32_t triangle = 0;  // the first index of its triangle in the part's index list
    float barycentric[3] = {1, 0, 0};
    float area = 0;              // the piece's area in part units squared
    float albedo[3] = {0, 0, 0};  // linear
    Vec3 normal;
    float metallic = 0, smoothness = 0, occlusion = 1;
    float emission[3] = {0, 0, 0};  // linear
};
void sample_surface(const ImpostorPart& part, float spacing, std::vector<SurfaceSample>& out);
// Pre-captured raw impostor channels stored under assets/impostors/<bake key>.impcap (magic "JAGEIMC1", deflated JAGEIMP4 + sources hash).
struct ImpostorCapture {
    core::Sha256 sources_hash;
    ImpostorBlob blob;
};
// Unsalted capture key for committed .impcap files (independent of fp_config_id); cache/derived keys stay salted via relaxed_key.
[[nodiscard]] core::Sha256 impostor_capture_key(const core::Sha256& raw_sources_hash, const ImpostorSettings& settings);
[[nodiscard]] std::string impostor_capture_relative_path(const core::Sha256& capture_key);
[[nodiscard]] std::vector<std::uint8_t> serialize_impostor_capture(const ImpostorCapture& capture);
[[nodiscard]] bool deserialize_impostor_capture(std::span<const std::uint8_t> bytes, ImpostorCapture& out, std::string* error = nullptr);
// Bounding sphere shared by CPU bake and GPU capture: box centre and farthest vertex distance (false when parts have no vertices).
[[nodiscard]] bool impostor_bounding_sphere(std::span<const ImpostorPart> parts, float center[3], float& radius) noexcept;

// The bake's sRGB encode of a linear value: the nearest 8-bit code, through tables built with detmath.
[[nodiscard]] std::uint8_t linear_to_srgb8(float linear) noexcept;

// The view grid, mirrored by impostor.slang: grid points k / (frames - 1) of the octahedral square, +Y at the centre.
[[nodiscard]] Vec3 impostor_frame_direction(std::uint32_t x, std::uint32_t y, std::uint32_t frames, ImpostorLayout layout) noexcept;
// The grid coordinate (0..frames - 1) of an object-space direction towards the viewer; Hemisphere clamps to the horizon.
[[nodiscard]] Vec2 impostor_grid_coordinate(const Vec3& to_viewer, std::uint32_t frames, ImpostorLayout layout) noexcept;
// A frame's image plane for an orthographic view along -direction; up is +Y, or -Z from straight above.
void impostor_frame_basis(const Vec3& direction, Vec3& right, Vec3& up) noexcept;
// The map's tiling and offset applied in uv with v from the bottom, the CPU twin of lit.slang's base_uv.
[[nodiscard]] Vec2 impostor_material_uv(const Vec2& uv, const float st[4]) noexcept;
// The frames a view blends (three, weights sum to one) or the nearest alone; frame index x + y * frames.
struct ImpostorFrames { std::uint32_t frame[3] = {0, 0, 0}; float weight[3] = {1, 0, 0}; };
[[nodiscard]] ImpostorFrames impostor_frames(const Vec3& to_viewer, std::uint32_t frames, ImpostorLayout layout, bool blend) noexcept;

}  // namespace jage::assets

JAGE_FP_STRICT_END
